#include "net/virtio_driver.h"
#include "async/async.h"
#include "io/pci.h"
#include "lib/print.h"
#include "machine/machine.h"
#include "memory/physmem.h"
#include "memory/vmm.h"
#include "net/byte_order.h"
#include "net/netif.h"
#include "structures/pcb.h" // impl::sleep_until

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
  uint32_t notify_bytes = 0;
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
  uint64_t deadline = rdtsc() + Sys::tsc_hz;
  while (common->device_status != 0) {
    if (rdtsc() >= deadline) return false;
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

// VirtqDesc flags
// constexpr uint16_t VIRTQ_DESC_F_NEXT = 1;
// read vs write flag:
constexpr uint16_t VIRTQ_DESC_F_WRITE = 2;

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
  if ((q.size & (q.size - 1)) != 0) return false;
  common->queue_size = q.size;

  // one zeroed frame per pt, kernel is gonna use the virtual addr, card phys
  const PPN desc_frame = physMem.alloc();
  const PPN avail_frame = physMem.alloc();
  const PPN used_frame = physMem.alloc();
  q.desc = (volatile VirtqDesc *)VA{desc_frame}.va();
  q.avail = (volatile VirtqAvail *)VA{avail_frame}.va();
  q.used = (volatile VirtqUsed *)VA{used_frame}.va();
  q.avail->flags = 1; // polling driver: suppress queue interrupts

  write64(&common->queue_desc, PA{desc_frame}.pa());
  write64(&common->queue_driver, PA{avail_frame}.pa());
  write64(&common->queue_device, PA{used_frame}.pa());

  // each queue's doorbell is at its own spot in the notify group
  uint64_t notify_offset = uint64_t(common->queue_notify_off) * regs.notify_off_multiplier;
  if ((notify_offset & 1) || notify_offset > regs.notify_bytes || regs.notify_bytes - notify_offset < 2) return false;
  q.doorbell = (volatile uint16_t *)(regs.notify + notify_offset);

  common->queue_enable = 1;
  return true;
}

// give card a buffer, return descriptor index to look in or -1 if full
int submit(Virtqueue &q, uint16_t slot, PA buffer, uint32_t len, uint16_t flags) {

  // num still needing to be processed
  const uint16_t outstanding = uint16_t(q.avail->idx - q.used->idx);
  if (outstanding >= q.size) {
    return -1;
  }

  // fill in the descriptors for the buffer into the queue
  q.desc[slot].addr = buffer.pa();
  q.desc[slot].len = len;
  q.desc[slot].flags = flags;
  q.desc[slot].next = 0;

  q.avail->ring[q.avail->idx % q.size] = slot;

  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  q.avail->idx = uint16_t(q.avail->idx + 1);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  *q.doorbell = q.index;

  return slot;
}

struct PacketQueue {

  // actual queue stuff + tracking array
  Virtqueue &q;
  UniqueRef<Packet> packets[QUEUE_MAX];

  // push packet data into the queue for processing
  void push(UniqueRef<Packet> packet, uint32_t len, uint16_t flags) {
    uint16_t slot = 0;
    while (slot < q.size && packets[slot] != nullptr) ++slot;
    if (slot == q.size) return;
    // Own the DMA buffer before publishing it to the device.
    packets[slot] = packet;
    if (submit(q, slot, packets[slot]->data_pa(), len, flags) < 0) {
      packets[slot] = nullptr;
      return;
    }
  }

  // the next packet the card is done with, and the bytes it wrote
  UniqueRef<Packet> pop(uint32_t &len) {
    UniqueRef<Packet> packet;
    if (q.last_used == q.used->idx)
      return packet;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    volatile VirtqUsedElem &e = q.used->ring[q.last_used % q.size];
    len = e.len;
    uint32_t id = e.id;
    q.last_used++;
    if (id >= q.size || packets[id] == nullptr) return packet;
    packet = packets[id];
    return packet;
  }
};

constexpr uint32_t NET_HEADER_BYTES = 12;

struct Mac {
  uint8_t bytes[6];
};
constexpr Mac MAC_BROADCAST{{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};

struct [[gnu::packed]] EthernetHeader {
  Mac dst;
  Mac src;
  uint16_t type; // big-endian
};
constexpr uint16_t ETHERTYPE_IPV4 = 0x0800;
constexpr uint16_t ETHERTYPE_ARP = 0x0806;

// "who has ip" and "ip is at mac" -- multi-byte fields big-endian
struct [[gnu::packed]] ArpPacket {
  uint16_t hardware_type; // 1 = Ethernet
  uint16_t protocol_type; // ETHERTYPE_IPV4
  uint8_t hardware_len;
  uint8_t protocol_len;
  uint16_t op; // ARP_REQUEST or ARP_REPLY
  Mac sender_mac;
  uint32_t sender_ip;
  Mac target_mac;
  uint32_t target_ip;
};
constexpr uint16_t ARP_REQUEST = 1;
constexpr uint16_t ARP_REPLY = 2;

class VirtioNet final : public NetIf {
public:
  // from hardcoded qemu network - usr network always 10.0.2.0/24,
  // we're 10.0.2.15, gateway is 10.0.2.2
  explicit VirtioNet(volatile uint8_t *mac_bytes)
      : NetIf("eth0", ipv4(10, 0, 2, 15), ipv4(255, 255, 255, 0), 1500) {
    gateway = ipv4(10, 0, 2, 2);
    for (int i = 0; i < 6; i++)
      mac.bytes[i] = mac_bytes[i];
  }

  Mac mac;
  PacketQueue rx{rx_queue};
  PacketQueue tx{tx_queue};

  // called by ip_output
  void transmit(UniqueRef<Packet> packet, Ipv4Addr next_hop) override {
    LockGuard g{lock};

    // easy case, just send it to everyone
    if (next_hop == IPV4_BROADCAST || is_multicast(next_hop) ||
        next_hop == (addr | ~netmask)) {
      Mac destination = MAC_BROADCAST;
      if (is_multicast(next_hop)) destination = Mac{{0x01, 0x00, 0x5e,
          uint8_t((next_hop >> 16) & 0x7f), uint8_t(next_hop >> 8), uint8_t(next_hop)}};
      send(packet, destination, ETHERTYPE_IPV4);
      return;
    }

    for (auto &entry : arp_cache) {
      if (entry.ip == next_hop) {
        send(packet, entry.mac, ETHERTYPE_IPV4);
        return;
      }
    }

    for (Waiting &w : waiting) {
      // if we dont know mac put in waiting list if there's some space in there,
      // drop if not
      if (w.packet == nullptr) {
        w.ip = next_hop;
        w.packet = packet;
        break;
      }
    }
    // who we goin to?
    sendArpRequest(ARP_REQUEST, MAC_BROADCAST, next_hop);
  }

  // hands every frame the card received up the stack (called by rx_task)
  void poll_rx() {
    while (true) {
      uint32_t len = 0;
      UniqueRef<Packet> frame;
      {
        LockGuard g{lock};
        frame = rx.pop(len);
        if (frame != nullptr) { // give the card a fresh buffer in its place
          rx.push(UniqueRef<Packet>{new Packet()}, Packet::MAX_PAYLOAD,
                  VIRTQ_DESC_F_WRITE);
        }
      }
      if (frame == nullptr)
        return;

      if (len < NET_HEADER_BYTES + sizeof(EthernetHeader) || len > Packet::MAX_PAYLOAD) continue;
      frame->append(len); // what the card wrote: virtio header + Ethernet frame
      // No checksum/GSO offload was negotiated.
      if (frame->data()[0] || frame->data()[1]) continue;
      frame->strip(NET_HEADER_BYTES);
      const uint16_t type = ntoh16(((EthernetHeader *)frame->data())->type);
      frame->strip(sizeof(EthernetHeader));

      if (type == ETHERTYPE_IPV4) {
        ip_input(frame, *this); // without the lock
      } else if (type == ETHERTYPE_ARP) {
        LockGuard g{lock};
        handle_arp(frame);
      }
    }
  }

private:
  SpinLock lock;

  struct ArpEntry {
    Ipv4Addr ip = 0;
    Mac mac;
  };
  ArpEntry arp_cache[16];
  uint32_t arp_next = 0; // entry to replace next

  struct Waiting {
    Ipv4Addr ip = 0;
    UniqueRef<Packet> packet; // empty = free slot
  };

  // packets waiting for an ARP reply

  Waiting waiting[8];
  // adds the Ethernet and virtio headers and gives the frame to the card
  void send(UniqueRef<Packet> packet, const Mac &dst, uint16_t type) {
    uint32_t unused;

    while (tx.pop(unused) != nullptr) {
    }

    auto *eth = (EthernetHeader *)packet->prepend(sizeof(EthernetHeader));
    eth->dst = dst;
    eth->src = mac;
    eth->type = hton16(type);
    __builtin_memset(packet->prepend(NET_HEADER_BYTES), 0, NET_HEADER_BYTES);

    const uint32_t len = packet->length(); // read before push takes the packet
    tx.push(packet, len, 0);
  }

  void sendArpRequest(uint16_t op, const Mac &to, Ipv4Addr target_ip) {
    UniqueRef<Packet> packet{new Packet()};
    auto *arp = (ArpPacket *)packet->append(sizeof(ArpPacket));
    arp->hardware_type = hton16(1);
    arp->protocol_type = hton16(ETHERTYPE_IPV4);
    arp->hardware_len = 6;
    arp->protocol_len = 4;
    arp->op = hton16(op);
    arp->sender_mac = mac;
    arp->sender_ip = hton32(addr);
    arp->target_mac = (op == ARP_REQUEST) ? Mac{} : to;
    arp->target_ip = hton32(target_ip);
    send(packet, to, ETHERTYPE_ARP);
  }

  // remember the sender, send what was waiting for it, answer requests for us
  void handle_arp(UniqueRef<Packet> &packet) {
    if (packet->length() < sizeof(ArpPacket)) return;
    const auto *arp = (const ArpPacket *)packet->data();
    if (ntoh16(arp->hardware_type) != 1 || ntoh16(arp->protocol_type) != ETHERTYPE_IPV4 ||
        arp->hardware_len != 6 || arp->protocol_len != 4 ||
        (ntoh16(arp->op) != ARP_REQUEST && ntoh16(arp->op) != ARP_REPLY)) return;
    if (arp->sender_mac.bytes[0] & 1) return;
    const Ipv4Addr ip = ntoh32(arp->sender_ip);
    const Mac sender_mac = arp->sender_mac;

    ArpEntry *entry = &arp_cache[arp_next];
    for (auto &e : arp_cache) {
      if (e.ip == ip)
        entry = &e;
    }
    if (entry == &arp_cache[arp_next])
      arp_next = (arp_next + 1) % 16;
    *entry = {ip, sender_mac};

    for (auto &w : waiting) {
      if (w.packet != nullptr && w.ip == ip) {
        send(w.packet, sender_mac, ETHERTYPE_IPV4); // moves it out of the slot
      }
    }

    if (ntoh16(arp->op) == ARP_REQUEST && ntoh32(arp->target_ip) == addr) {
      sendArpRequest(ARP_REPLY, sender_mac, ip);
    }
  }
};

// check for received frames each ms, sleeps if not
async<void> rx_task(VirtioNet *nic) {
  while (true) {
    nic->poll_rx();
    co_await impl::sleep_until(rdtsc() + Sys::tsc_hz / 1000);
  }
}

} // namespace

void virtio_net_init() {
  auto nic = PCI::find(VIRTIO_VENDOR_ID, VIRTIO_NET_DEVICE_ID);
  if (!nic.has_value()) {
    nic = PCI::find(VIRTIO_VENDOR_ID, 0x1000);
    if (!nic.has_value())
      return;
  }

  // let card anwer its bars and read or write ram itself
  const uint32_t command = nic->read(PCI_COMMAND) & 0xFFFF;
  nic->write(PCI_COMMAND,
             command | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER);

  // find each reg group and make a kernel ptr to it
  VirtioRegisters regs{};
  volatile uint8_t *mapped_bar[6] = {}; // each BAR is mapped once, when needed

  uint32_t cap = nic->read(PCI_CAPABILITY_POINTER) & 0xFC;
  bool seen[256]{};

  while (cap != 0) {
    if (cap < 0x40 || cap > 0xFC || seen[cap]) return;
    seen[cap] = true;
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
      uint8_t cap_len = header >> 16;
      if (cap_len < (cfg_type == VIRTIO_CAP_NOTIFY ? 20 : 16) || cap + cap_len > 256) return;
      const uint32_t bar = nic->read(cap + 4) & 0xFF;
      const uint32_t offset = nic->read(cap + 8);
      const uint32_t length = nic->read(cap + 12);

      // ignore bar nums over 5
      if (bar < 6) {
        const PCI::Bar window = nic->bar(bar);
        if (offset > window.bytes || length > window.bytes - offset) return;
        uint32_t needed = cfg_type == VIRTIO_CAP_COMMON ? sizeof(VirtioCommonConfig) :
            cfg_type == VIRTIO_CAP_DEVICE ? 6 : cfg_type == VIRTIO_CAP_NOTIFY ? 2 : 1;
        if (length < needed) return;

        // map bar phys window into kernel mem the when we need a group in it
        if (mapped_bar[bar] == nullptr) {
          mapped_bar[bar] =
              (volatile uint8_t *)VMM::map_device(window.pa, window.bytes).va();
        }
        *group = mapped_bar[bar] + offset;

        if (cfg_type == VIRTIO_CAP_NOTIFY) {
          regs.notify_off_multiplier = nic->read(cap + 16);
          regs.notify_bytes = length;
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
  // KPRINT("virtio-net queues: rx size ?, tx size ?\n",
  // Dec(rx_queue.size),Dec(tx_queue.size));

  // tell the card the driver is ready
  common->device_status = common->device_status | STATUS_DRIVER_OK;

  // first 6 bytes = mac
  // test print for now
  volatile uint8_t *mac = regs.device;
  // KPRINT("virtio-net MAC ?:?:?:?:?:?\n", mac[0], mac[1], mac[2], mac[3],
  // mac[4], mac[5]);

  // the interface IPv4 sends through
  VirtioNet *eth0 = new VirtioNet(mac);

  // buffers for card to receive into and checking task
  for (uint16_t i = 0; i < rx_queue.size; i++) {
    eth0->rx.push(UniqueRef<Packet>{new Packet()}, Packet::MAX_PAYLOAD,
                  VIRTQ_DESC_F_WRITE);
  }
  rx_task(eth0);

  register_netif(eth0);
  KPRINT("virtio-net: eth0 up, 10.0.2.15/24 gateway 10.0.2.2\n");
}

} // namespace Net
