#ifndef CHIPSET_NATIVE_H
#define CHIPSET_NATIVE_H

#include <exec/libraries.h>
#include "chipset_provider.h"

enum ChipsetConnectResult {
    CHIPSET_CONNECT_ACTIVE = 0,
    CHIPSET_CONNECT_DISABLED,
    CHIPSET_CONNECT_INVALID,
    CHIPSET_CONNECT_UNAVAILABLE,
    CHIPSET_CONNECT_INCOMPATIBLE
};

struct ChipsetConnection {
    struct Library *library;
    const struct ChipsetProvider *provider;
};

/* Pass a zeroed, disconnected object. EXISTING never tries OpenLibrary.
 * Only an explicit RIGEL request opens the provider. Failures never activate
 * another backend. One connection belongs to one prospective guest context. */
enum ChipsetConnectResult chipset_native_connect(struct ChipsetConnection *connection,
    enum ChipsetProfile requested_profile);

/* The caller must destroy all contexts before disconnecting. */
void chipset_native_disconnect(struct ChipsetConnection *connection);

#endif
