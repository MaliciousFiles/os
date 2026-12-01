#pragma once

namespace Net {
// Finds the virtio-net card (if QEMU has one) and prints its MAC.
void virtio_net_init();
}
