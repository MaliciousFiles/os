#include "net/virtio_driver.h"
#include "io/pci.h"
#include "lib/print.h"
#include "memory/vmm.h"

#include <cstdint>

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

} // namespace

void virtio_net_init() {
  auto nic = PCI::find(VIRTIO_VENDOR_ID, VIRTIO_NET_DEVICE_ID);
  if (!nic.has_value()) {
    return;
  }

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

  // first 6 bytes = mac 
  //test print for now
  volatile uint8_t *mac = regs.device;
  KPRINT("virtio-net MAC ?:?:?:?:?:?\n", mac[0], mac[1], mac[2], mac[3], mac[4],
         mac[5]);
}

} // namespace Net
