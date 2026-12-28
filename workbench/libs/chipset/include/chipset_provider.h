#ifndef CHIPSET_PROVIDER_H
#define CHIPSET_PROVIDER_H

#include "chipset.h"

/* Private native experiment. Callers must hold chipset.library open until all
 * contexts, function pointers and callbacks have ceased to be in use. */
#define CHIPSET_PROVIDER_ABI 7u

struct ChipsetProvider {
    uint32_t abi;
    uint32_t size;
    Chipset *(*open)(const struct ChipsetConfig *config);
    void (*close)(Chipset *chipset);
    void (*reset)(Chipset *chipset);
    struct ChipsetState (*state)(const Chipset *chipset);
    bool (*sync)(Chipset *chipset, uint64_t time_cck);
    enum ChipsetAccess (*read)(Chipset *chipset, uint64_t time_cck,
        uint32_t address, uint8_t size, uint32_t *value);
    enum ChipsetAccess (*write)(Chipset *chipset, uint64_t time_cck,
        uint32_t address, uint8_t size, uint32_t value);
    bool (*frame)(const Chipset *chipset, struct ChipsetImage *frame);
    bool (*sound_rate)(Chipset *chipset, uint32_t rate_hz);
    uint32_t (*sound_read)(Chipset *chipset, int16_t *out, uint32_t max_frames);
    uint32_t (*serial_read)(Chipset *chipset, struct ChipsetSerialWord *out, uint32_t max_words);
    uint32_t (*serial_lost)(const Chipset *chipset);
    uint32_t (*serial_write)(Chipset *chipset, const uint16_t *words, uint32_t count);
    bool (*key)(Chipset *chipset, uint8_t code, bool pressed);
    bool (*port)(Chipset *chipset, uint8_t port, uint16_t counters, uint8_t buttons);
};

#endif
