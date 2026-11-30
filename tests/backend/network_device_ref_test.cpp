// SPDX-License-Identifier: GPL-2.0-or-later
//
// network_device_ref_test — the device reference a controller packet
// thread hands to the request handlers (NetworkServerDeviceRef.h).
//
// Regression: a keyboard and mouse that dropped off USB and came back
// kept their list positions but got new controller IDs. The packet
// thread passed the ID to handlers that read it as a list index for
// protocol-4 clients (the engine), so every color write to those two
// devices was refused as an invalid ID and they stayed dark.

#include "NetworkServerDeviceRef.h"

#include <cstdio>

static int checks   = 0;
static int failures = 0;

#define CHECK(x) do { ++checks; if(!(x)) { ++failures; \
    std::printf("FAIL line %d: %s\n", __LINE__, #x); } } while(0)

int main()
{
    /* Before any device re-registers, ID and index are equal. */
    CHECK(NetworkServerQueuedDeviceRef(4, 5, 5) == 5);
    CHECK(NetworkServerQueuedDeviceRef(6, 5, 5) == 5);

    /* Seven controllers; the keyboard at index 5 re-registered and
       now carries ID 9. Clients below protocol 6 address by index. */
    CHECK(NetworkServerQueuedDeviceRef(4, 9, 5) == 5);
    CHECK(NetworkServerQueuedDeviceRef(5, 9, 5) == 5);
    CHECK(NetworkServerQueuedDeviceRef(0, 9, 5) == 5);

    /* Protocol 6 and later address by ID. */
    CHECK(NetworkServerQueuedDeviceRef(6, 9, 5) == 9);
    CHECK(NetworkServerQueuedDeviceRef(7, 9, 5) == 9);

    std::printf("network device ref: %d checks, %d failures\n",
                checks, failures);
    return failures ? 1 : 0;
}
