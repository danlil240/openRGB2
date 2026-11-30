/*---------------------------------------------------------*\
| NetworkServerDeviceRef.h                                  |
|                                                           |
|   Which device reference a queued controller packet is    |
|   resolved with (openrgb2)                                |
|                                                           |
|   This file is part of the OpenRGB project                |
|   SPDX-License-Identifier: GPL-2.0-or-later               |
\*---------------------------------------------------------*/

#pragma once

/*---------------------------------------------------------*\
| A controller packet thread knows its controller two ways: |
| the stable ID (never reused; a device that re-registers   |
| gets a new one) and the current list index.               |
|                                                           |
| The request handlers resolve their device argument with   |
| NetworkServer::index_from_id, which reads it as an ID for |
| protocol >= 6 clients and as a list INDEX for older ones. |
| The thread must therefore hand over the reference the     |
| client's protocol expects. Passing the ID to an older     |
| client's handler works only until the first device        |
| re-registers: after that the ID is past the end of the    |
| list (or names another controller) and every color write  |
| to that device is refused as an invalid ID.               |
\*---------------------------------------------------------*/
inline unsigned int NetworkServerQueuedDeviceRef
    (
    unsigned int    client_protocol_version,
    unsigned int    controller_id,
    unsigned int    controller_index
    )
{
    return((client_protocol_version >= 6) ? controller_id : controller_index);
}
