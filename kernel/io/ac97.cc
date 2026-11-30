#include "io/ac97.h"




constexpr uint16_t AC97_VENDOR_ID = 0x8086;
constexpr uint16_t AC97_DEVICE_ID = 0x2415;
constexpr uint32_t AC97_MEMORY_BAR = 2;

//will change this once i figure out the actual name of stuff
static PCI::Function find_audio_driver() {
    auto ac97 = PCI::find(AC97_VENDOR_ID, AC97_DEVICE_ID);
    if (!ac97) {
        KPANIC("? not found\n", "the ac97 (audio driver device)");
    }
    return ac97;
}

AC97Driver::AC97Driver() : device(find_audio_driver()) {}

void AC97Driver::initialize() {
    //regoster the driver
    //read both bars and validate them
    //enable pci iospace and bus mastering
    // implement the port io helpers
    auto mixer = device.io_bar(0);
    auto busMaster = device.io_bar(1);


    if (mixer.size < 0x100 || busMaster.size < 0x40) {
        return false;
    }

    mixerBase = mixer.port;
    busMasterBase = busMaster.port;

    constexpr uint32_t COMMAND_IO = 1u;
    constexpr uint32_t COMMAND_BUS_MASTER = 1u << 2;

    uint32_t command = device.read(COMMAND) & 0xFFFFu;

    device.write(COMMAND, command | COMMAND_IO | COMMAND_BUS_MASTER);

    uint3@_t globalStatus = inl(busMasterBase + 0x30);

    return true;

}

void AC97Driver::startPlayback() {

}

void AC97Driver::stopPlayback() {

}

void AC97Driver::submitAudio() {

}