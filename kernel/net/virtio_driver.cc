#include "net/virtio_driver.h"
#include "async/async.h"
#include "io/pci.h"
#include "lib/print.h"
#include "machine/machine.h"
#include "memory/physmem.h"
#include "memory/vmm.h"
#include "net/byte_order.h"
#include "net/netif.h"
#include "structures/pcb.h"

namespace Net {

namespace {

constexpr uint16_t VIRTIO_VENDOR_ID = 0x1AF4;
constexpr uint16_t VIRTIO_NET_DEVICE_ID = 0x1041;

constexpr uint32_t PCI_CAPABILITY_POINTER = 0x34;

constexpr uint8_t PCI_CAP_ID_VENDOR_SPECIFIC = 0x09;

constexpr uint32_t PCI_COMMAND = 0x04;
constexpr uint32_t PCI_COMMAND_MEMORY = 1 << 1;
constexpr uint32_t PCI_COMMAND_BUS_MASTER = 1 << 2;

constexpr uint8_t VIRTIO_CAP_COMMON = 1; // status, features, queue setup
constexpr uint8_t VIRTIO_CAP_NOTIFY = 2; // doorbells
constexpr uint8_t VIRTIO_CAP_ISR = 3;    // interrupt status
constexpr uint8_t VIRTIO_CAP_DEVICE = 4; // MAC address

struct VirtioRegisters {
  volatile uint8_t *common = nullptr;
  volatile uint8_t *notify = nullptr;
  volatile uint8_t *isr = nullptr;
  volatile uint8_t *device = nullptr;
  uint32_t notify_off_multiplier = 0;
  uint32_t notify_bytes = 0;
};

// Little-endian MMIO layout
struct VirtioCommonConfig {
  uint32_t device_feature_select; // 0x00
  uint32_t device_feature;        // 0x04 read-only
  uint32_t driver_feature_select; // 0x08
  uint32_t driver_feature;        // 0x0C
  uint16_t config_msix_vector;    // 0x10
  uint16_t num_queues;            // 0x12  (read-only)
  uint8_t device_status;          // 0x14
  uint8_t config_generation;      // 0x15  (read-only)

  uint16_t queue_select;      // 0x16
  uint16_t queue_size;        // 0x18
  uint16_t queue_msix_vector; // 0x1A
  uint16_t queue_enable;      // 0x1C
  uint16_t queue_notify_off;  // 0x1E  (read-only)
  uint64_t queue_desc;        // 0x20 descriptor table PA
  uint64_t queue_driver;      // 0x28 available ring PA
  uint64_t queue_device;      // 0x30 used ring PA
};

// Zero resets device status
constexpr uint8_t STATUS_ACKNOWLEDGE = 1;
constexpr uint8_t STATUS_DRIVER = 2;
constexpr uint8_t STATUS_DRIVER_OK = 4;
constexpr uint8_t STATUS_FEATURES_OK = 8;
constexpr uint8_t STATUS_FAILED = 128;

constexpr uint64_t VIRTIO_NET_F_MAC = UINT64_C(1) << 5;
constexpr uint64_t VIRTIO_F_VERSION_1 = UINT64_C(1) << 32;

bool handshake(volatile VirtioCommonConfig *common) {
  common->device_status = 0;
  uint64_t deadline = rdtsc() + Sys::tsc_hz;
  while (common->device_status != 0) {
    if (rdtsc() >= deadline) return false;
    pause();
  }

  uint8_t status = STATUS_ACKNOWLEDGE;
  common->device_status = status;
  status |= STATUS_DRIVER;
  common->device_status = status;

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

  status |= STATUS_FEATURES_OK;
  common->device_status = status;
  if ((common->device_status & STATUS_FEATURES_OK) == 0) {
    KPRINT("virtio-net: card rejected our features\n");
    common->device_status = status | STATUS_FAILED;
    return false;
  }

  return true;
}

constexpr uint16_t RX_QUEUE = 0;
constexpr uint16_t TX_QUEUE = 1;

// Each ring fits one frame
constexpr uint16_t QUEUE_MAX = 256;

struct VirtqDesc {
  uint64_t addr;
  uint32_t len;
  uint16_t flags;

  uint16_t next;
};

constexpr uint16_t VIRTQ_DESC_F_WRITE = 2;

struct VirtqAvail {
  uint16_t flags;
  uint16_t idx;
  uint16_t ring[QUEUE_MAX];
};

struct VirtqUsedElem {
  uint32_t id;
  uint32_t len;
};
struct VirtqUsed {
  uint16_t flags;
  uint16_t idx;
  VirtqUsedElem ring[QUEUE_MAX];
};

struct Virtqueue {
  uint16_t index = 0;

  uint16_t size = 0;
  volatile VirtqDesc *desc = nullptr;
  volatile VirtqAvail *avail = nullptr;
  volatile VirtqUsed *used = nullptr;

  volatile uint16_t *doorbell = nullptr;

  uint16_t last_used = 0;
};

Virtqueue rx_queue;
Virtqueue tx_queue;

// MMIO requires 32-bit accesses
void write64(volatile uint64_t *reg, uint64_t value) {
  volatile uint32_t *halves = (volatile uint32_t *)reg;
  halves[0] = uint32_t(value);
  halves[1] = uint32_t(value >> 32);
}

bool setupQueue(volatile VirtioCommonConfig *common,
                const VirtioRegisters &regs, uint16_t index, Virtqueue &q) {
  common->queue_select = index;

  const uint16_t max = common->queue_size;
  if (max == 0) {
    KPRINT("virtio-net: card has no queue ?\n", index);
    return false;
  }

  q.index = index;
  q.size = max < QUEUE_MAX ? max : QUEUE_MAX;
  if ((q.size & (q.size - 1)) != 0) return false;
  common->queue_size = q.size;

  const PPN desc_frame = physMem.alloc();
  const PPN avail_frame = physMem.alloc();
  const PPN used_frame = physMem.alloc();
  q.desc = (volatile VirtqDesc *)VA{desc_frame}.va();
  q.avail = (volatile VirtqAvail *)VA{avail_frame}.va();
  q.used = (volatile VirtqUsed *)VA{used_frame}.va();
  q.avail->flags = 1; // Suppress interrupts while polling

  write64(&common->queue_desc, PA{desc_frame}.pa());
  write64(&common->queue_driver, PA{avail_frame}.pa());
  write64(&common->queue_device, PA{used_frame}.pa());

  uint64_t notify_offset = uint64_t(common->queue_notify_off) * regs.notify_off_multiplier;
  if ((notify_offset & 1) || notify_offset > regs.notify_bytes || regs.notify_bytes - notify_offset < 2) return false;
  q.doorbell = (volatile uint16_t *)(regs.notify + notify_offset);

  common->queue_enable = 1;
  return true;
}

int submit(Virtqueue &q, uint16_t slot, PA buffer, uint32_t len, uint16_t flags) {

  const uint16_t outstanding = uint16_t(q.avail->idx - q.used->idx);
  if (outstanding >= q.size) {
    return -1;
  }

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

  Virtqueue &q;
  UniqueRef<Packet> packets[QUEUE_MAX];

  void push(UniqueRef<Packet> packet, uint32_t len, uint16_t flags) {
    uint16_t slot = 0;
    while (slot < q.size && packets[slot] != nullptr) ++slot;
    if (slot == q.size) return;
    // Own buffer before publishing descriptor
    packets[slot] = packet;
    if (submit(q, slot, packets[slot]->data_pa(), len, flags) < 0) {
      packets[slot] = nullptr;
      return;
    }
  }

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

// Multibyte ARP fields are big-endian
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
  // QEMU user-network defaults
  explicit VirtioNet(volatile uint8_t *mac_bytes)
      : NetIf("eth0", ipv4(10, 0, 2, 15), ipv4(255, 255, 255, 0), 1500) {
    gateway = ipv4(10, 0, 2, 2);
    for (int i = 0; i < 6; i++)
      mac.bytes[i] = mac_bytes[i];
  }

  Mac mac;
  PacketQueue rx{rx_queue};
  PacketQueue tx{tx_queue};

  void transmit(UniqueRef<Packet> packet, Ipv4Addr next_hop) override {
    LockGuard g{lock};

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
      if (w.packet == nullptr) {
        w.ip = next_hop;
        w.packet = packet;
        break;
      }
    }
    sendArpRequest(ARP_REQUEST, MAC_BROADCAST, next_hop);
  }

  void poll_rx() {
    while (true) {
      uint32_t len = 0;
      UniqueRef<Packet> frame;
      {
        LockGuard g{lock};
        frame = rx.pop(len);
        if (frame != nullptr) {
          rx.push(UniqueRef<Packet>{new Packet()}, Packet::MAX_PAYLOAD,
                  VIRTQ_DESC_F_WRITE);
        }
      }
      if (frame == nullptr)
        return;

      if (len < NET_HEADER_BYTES + sizeof(EthernetHeader) || len > Packet::MAX_PAYLOAD) continue;
      frame->append(len);
      // Offload was not negotiated
      if (frame->data()[0] || frame->data()[1]) continue;
      frame->strip(NET_HEADER_BYTES);
      const uint16_t type = ntoh16(((EthernetHeader *)frame->data())->type);
      frame->strip(sizeof(EthernetHeader));

      if (type == ETHERTYPE_IPV4) {
        ip_input(frame, *this); // Driver lock released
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
  uint32_t arp_next = 0;

  struct Waiting {
    Ipv4Addr ip = 0;
    UniqueRef<Packet> packet; // empty = free slot
  };


  Waiting waiting[8];
  void send(UniqueRef<Packet> packet, const Mac &dst, uint16_t type) {
    uint32_t unused;

    while (tx.pop(unused) != nullptr) {
    }

    auto *eth = (EthernetHeader *)packet->prepend(sizeof(EthernetHeader));
    eth->dst = dst;
    eth->src = mac;
    eth->type = hton16(type);
    __builtin_memset(packet->prepend(NET_HEADER_BYTES), 0, NET_HEADER_BYTES);

    const uint32_t len = packet->length(); // Before ownership transfer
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
        send(w.packet, sender_mac, ETHERTYPE_IPV4);
      }
    }

    if (ntoh16(arp->op) == ARP_REQUEST && ntoh32(arp->target_ip) == addr) {
      sendArpRequest(ARP_REPLY, sender_mac, ip);
    }
  }
};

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

  const uint32_t command = nic->read(PCI_COMMAND) & 0xFFFF;
  nic->write(PCI_COMMAND,
             command | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER);

  VirtioRegisters regs{};
  volatile uint8_t *mapped_bar[6] = {};

  uint32_t cap = nic->read(PCI_CAPABILITY_POINTER) & 0xFC;
  bool seen[256]{};

  while (cap != 0) {
    if (cap < 0x40 || cap > 0xFC || seen[cap]) return;
    seen[cap] = true;
    const uint32_t header = nic->read(cap);
    const uint8_t id = header & 0xFF;
    const uint8_t cfg_type = header >> 24;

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

    // First capability wins
    if (group != nullptr && *group == nullptr) {
      uint8_t cap_len = header >> 16;
      if (cap_len < (cfg_type == VIRTIO_CAP_NOTIFY ? 20 : 16) || cap + cap_len > 256) return;
      const uint32_t bar = nic->read(cap + 4) & 0xFF;
      const uint32_t offset = nic->read(cap + 8);
      const uint32_t length = nic->read(cap + 12);

      if (bar < 6) {
        const PCI::Bar window = nic->bar(bar);
        if (offset > window.bytes || length > window.bytes - offset) return;
        uint32_t needed = cfg_type == VIRTIO_CAP_COMMON ? sizeof(VirtioCommonConfig) :
            cfg_type == VIRTIO_CAP_DEVICE ? 6 : cfg_type == VIRTIO_CAP_NOTIFY ? 2 : 1;
        if (length < needed) return;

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

    cap = (header >> 8) & 0xFC;
  }

  if (regs.common == nullptr || regs.notify == nullptr || regs.isr == nullptr ||
      regs.device == nullptr) {
    KPRINT("missing a register group, ignoring the card\n");
    return;
  }

  volatile VirtioCommonConfig *common =
      (volatile VirtioCommonConfig *)regs.common;
  if (!handshake(common)) {
    return;
  }

  if (!setupQueue(common, regs, RX_QUEUE, rx_queue) ||
      !setupQueue(common, regs, TX_QUEUE, tx_queue)) {
    common->device_status = common->device_status | STATUS_FAILED;
    return;
  }


  common->device_status = common->device_status | STATUS_DRIVER_OK;

  volatile uint8_t *mac = regs.device;

  VirtioNet *eth0 = new VirtioNet(mac);

  for (uint16_t i = 0; i < rx_queue.size; i++) {
    eth0->rx.push(UniqueRef<Packet>{new Packet()}, Packet::MAX_PAYLOAD,
                  VIRTQ_DESC_F_WRITE);
  }
  rx_task(eth0);

  register_netif(eth0);
  KPRINT("virtio-net: eth0 up, 10.0.2.15/24 gateway 10.0.2.2\n");
}

} // namespace Net
