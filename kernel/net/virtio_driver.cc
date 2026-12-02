#include "net/virtio_driver.h"
#include "io/pci.h"
#include "lib/print.h"
#include "machine/machine.h"
#include "memory/physmem.h"
#include "memory/vmm.h"

namespace Net {

namespace {

// ids of QEMUs virtio network card.
constexpr uint16_t VIRTIO_VENDOR_ID = 0x1AF4;
constexpr uint16_t VIRTIO_NET_DEVICE_ID = 0x1041;

// Config space offset that holds the offset of the first capability - like head
// of list
constexpr uint32_t PCI_CAPABILITY_POINTER = 0x34;

// id actually used by virtio
constexpr uint8_t PCI_CAP_ID_VENDOR_SPECIFIC = 0x09;

// PCI command registers
constexpr uint32_t PCI_COMMAND = 0x04;
constexpr uint32_t PCI_COMMAND_MEMORY = 1 << 1;
constexpr uint32_t PCI_COMMAND_BUS_MASTER = 1 << 2;

// A virtio capability's cfg_type -- which register group it describes.
constexpr uint8_t VIRTIO_CAP_COMMON = 1; // status, features, queue setup
constexpr uint8_t VIRTIO_CAP_NOTIFY = 2; // doorbells
constexpr uint8_t VIRTIO_CAP_ISR = 3;    // interrupt status
constexpr uint8_t VIRTIO_CAP_DEVICE = 4; // device-specific (for net: the MAC)

// mmio to card register groups, so doesn't actually touch ram, so needs to be
// volatile
struct VirtioRegisters {
  volatile uint8_t *common = nullptr;
  volatile uint8_t *notify = nullptr;
  volatile uint8_t *isr = nullptr;
  volatile uint8_t *device = nullptr;
  uint32_t notify_off_multiplier = 0;
};

// common group/control panel for device layout, in little endian
struct VirtioCommonConfig {
  // 64 feature bits but u can only access 32 at a time.
  uint32_t device_feature_select; // 0x00
  uint32_t device_feature;        // 0x04  what the card offers (read-only)
  uint32_t driver_feature_select; // 0x08
  uint32_t driver_feature;        // 0x0C  what the driver accepts
  uint16_t config_msix_vector;    // 0x10
  uint16_t num_queues;            // 0x12  (read-only)
  uint8_t device_status;          // 0x14  the STATUS_* bits below
  uint8_t config_generation;      // 0x15  (read-only)

  // per queue fields to describe field picked by queue select
  uint16_t queue_select;      // 0x16
  uint16_t queue_size;        // 0x18
  uint16_t queue_msix_vector; // 0x1A
  uint16_t queue_enable;      // 0x1C
  uint16_t queue_notify_off;  // 0x1E  (read-only)
  uint64_t queue_desc;        // 0x20  physical address of the descriptor table
  uint64_t queue_driver;      // 0x28  physical address of the available ring
  uint64_t queue_device;      // 0x30  physical address of the used ring
};

// device_status bits, write 0 to reset
constexpr uint8_t STATUS_ACKNOWLEDGE = 1; // "I see you"
constexpr uint8_t STATUS_DRIVER = 2;      // "I know how to drive you"
constexpr uint8_t STATUS_DRIVER_OK = 4;   // "I'm ready, start working"
constexpr uint8_t STATUS_FEATURES_OK = 8; // "these are the features we'll use"
constexpr uint8_t STATUS_FAILED = 128;    // "I give up on this card"

// Feature bits the driver needs
constexpr uint64_t VIRTIO_NET_F_MAC = UINT64_C(1) << 5;
constexpr uint64_t VIRTIO_F_VERSION_1 = UINT64_C(1) << 32;

// do whole handshake - reset card, introduce driver, agree on features, false
// if fail
bool handshake(volatile VirtioCommonConfig *common) {
  common->device_status = 0;
  while (common->device_status != 0) {
    pause();
  }

  // introduce driver
  uint8_t status = STATUS_ACKNOWLEDGE;
  common->device_status = status;
  status |= STATUS_DRIVER;
  common->device_status = status;

  // check and accept needed feattures
  common->device_feature_select = 0;
  uint64_t offered = common->device_feature;
  common->device_feature_select = 1;
  offered |= uint64_t(common->device_feature) << 32;

  constexpr uint64_t wanted = VIRTIO_F_VERSION_1 | VIRTIO_NET_F_MAC;
  if ((offered & wanted) != wanted) {
    KPRINT("card offers features ?, need ?\n", offered, wanted);
    common->device_status = status | STATUS_FAILED;
    return false;
  }

  common->driver_feature_select = 0;
  common->driver_feature = uint32_t(wanted);
  common->driver_feature_select = 1;
  common->driver_feature = uint32_t(wanted >> 32);

  // lock in features or fail if fails
  status |= STATUS_FEATURES_OK;
  common->device_status = status;
  if ((common->device_status & STATUS_FEATURES_OK) == 0) {
    KPRINT("virtio-net: card rejected our features\n");
    common->device_status = status | STATUS_FAILED;
    return false;
  }

  return true;
}

// virtqueues -- arrays mapped directly in ram, mmio, transmit and receive one
constexpr uint16_t RX_QUEUE = 0;
constexpr uint16_t TX_QUEUE = 1;

// max num of entries per queue, sized so fits 1 frame
constexpr uint16_t QUEUE_MAX = 256;

// one buffer/descriptor item
struct VirtqDesc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;

  // next descriptor, but only if indicated necessary by flags
  uint16_t next;
};

// driver to card ring that says which descriptors are ready for the card to use
struct VirtqAvail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[QUEUE_MAX];
};

// used ring, card to driver, holds descriptor ind and bytes card wrote
struct VirtqUsedElem {
  uint32_t id;
  uint32_t len;
};
struct VirtqUsed {
  uint16_t flags;
  uint16_t idx;
  VirtqUsedElem ring[QUEUE_MAX];
};

// one queue's state
struct Virtqueue {
  // RX_QUEUE or TX_QUEUE
  uint16_t index = 0;

  // num descriptors
  uint16_t size = 0;
  volatile VirtqDesc *desc = nullptr;
  volatile VirtqAvail *avail = nullptr;
  volatile VirtqUsed *used = nullptr;

  // put index here to ring the metaphorical doorbell
  volatile uint16_t *doorbell = nullptr;

  uint16_t last_used = 0;
};

Virtqueue rx_queue;
Virtqueue tx_queue;

// the spec only allows 32-bit accesses to 64-bit registers, so write two halves
void write64(volatile uint64_t *reg, uint64_t value) {
  volatile uint32_t *halves = (volatile uint32_t *)reg;
  halves[0] = uint32_t(value);
  halves[1] = uint32_t(value >> 32);
}

// set up a queeu, pick the size, give card phys addr of parts
bool setupQueue(volatile VirtioCommonConfig *common,
                const VirtioRegisters &regs, uint16_t index, Virtqueue &q) {
  // all the queue_* registers below now refer to this queue
  common->queue_select = index;

  // the card's max size, 0 = no such queue
  const uint16_t max = common->queue_size;
  if (max == 0) {
    KPRINT("virtio-net: card has no queue ?\n", index);
    return false;
  }

  q.index = index;
  q.size = max < QUEUE_MAX ? max : QUEUE_MAX;
  common->queue_size = q.size;

  // one zeroed frame per pt, kernel is gonna use the virtual addr, card phys
  const PPN desc_frame = physMem.alloc();
  const PPN avail_frame = physMem.alloc();
  const PPN used_frame = physMem.alloc();
  q.desc = (volatile VirtqDesc *)VA{desc_frame}.va();
  q.avail = (volatile VirtqAvail *)VA{avail_frame}.va();
  q.used = (volatile VirtqUsed *)VA{used_frame}.va();

  write64(&common->queue_desc, PA{desc_frame}.pa());
  write64(&common->queue_driver, PA{avail_frame}.pa());
  write64(&common->queue_device, PA{used_frame}.pa());

  // each queue's doorbell is at its own spot in the notify group
  q.doorbell =
      (volatile uint16_t *)(regs.notify + uint32_t(common->queue_notify_off) *
                                              regs.notify_off_multiplier);

  common->queue_enable = 1;
  return true;
}

} // namespace

void virtio_net_init() {
  auto nic = PCI::find(VIRTIO_VENDOR_ID, VIRTIO_NET_DEVICE_ID);
  if (!nic.has_value()) {
    return;
  }

  //let card anwer its bars and read or write ram itself
  const uint32_t command = nic->read(PCI_COMMAND) & 0xFFFF;
  nic->write(PCI_COMMAND,
             command | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER);

  // find each reg group and make a kernel ptr to it
  VirtioRegisters regs{};
  volatile uint8_t *mapped_bar[6] = {}; // each BAR is mapped once, when needed

  uint32_t cap = nic->read(PCI_CAPABILITY_POINTER) & 0xFC;

  while (cap != 0) {
    const uint32_t header = nic->read(cap);
    const uint8_t id = header & 0xFF;
    const uint8_t cfg_type = header >> 24;

    // which field of regs this capability fills in
    volatile uint8_t **group = nullptr;
    if (id == PCI_CAP_ID_VENDOR_SPECIFIC) {
      switch (cfg_type) {
      case VIRTIO_CAP_COMMON:
        group = &regs.common;
        break;
      case VIRTIO_CAP_NOTIFY:
        group = &regs.notify;
        break;
      case VIRTIO_CAP_ISR:
        group = &regs.isr;
        break;
      case VIRTIO_CAP_DEVICE:
        group = &regs.device;
        break;
      }
    }

    // can be duplicates, so use first one
    if (group != nullptr && *group == nullptr) {
      const uint32_t bar = nic->read(cap + 4) & 0xFF;
      const uint32_t offset = nic->read(cap + 8);

      // ignore bar nums over 5
      if (bar < 6) {

        // map bar phys window into kernel mem the when we need a group in it
        if (mapped_bar[bar] == nullptr) {
          const PCI::Bar window = nic->bar(bar);
          mapped_bar[bar] =
              (volatile uint8_t *)VMM::map_device(window.pa, window.bytes).va();
        }
        *group = mapped_bar[bar] + offset;

        if (cfg_type == VIRTIO_CAP_NOTIFY) {
          regs.notify_off_multiplier = nic->read(cap + 16);
        }
      }
    }

    // next one
    cap = (header >> 8) & 0xFC;
  }

  if (regs.common == nullptr || regs.notify == nullptr || regs.isr == nullptr ||
      regs.device == nullptr) {
    KPRINT("missing a register group, ignoring the card\n");
    return;
  }

  // reset the card and agree on features
  volatile VirtioCommonConfig *common =
      (volatile VirtioCommonConfig *)regs.common;
  if (!handshake(common)) {
    return;
  }

  // set up the rx and tx virtqueues
  if (!setupQueue(common, regs, RX_QUEUE, rx_queue) ||
      !setupQueue(common, regs, TX_QUEUE, tx_queue)) {
    common->device_status = common->device_status | STATUS_FAILED;
    return;
  }

  // test print for now
  KPRINT("virtio-net queues: rx size ?, tx size ?\n", Dec(rx_queue.size),
         Dec(tx_queue.size));

  // tell the card the driver is ready
  common->device_status = common->device_status | STATUS_DRIVER_OK;

  // first 6 bytes = mac
  // test print for now
  volatile uint8_t *mac = regs.device;
  KPRINT("virtio-net MAC ?:?:?:?:?:?\n", mac[0], mac[1], mac[2], mac[3], mac[4],
         mac[5]);
}

} // namespace Net
