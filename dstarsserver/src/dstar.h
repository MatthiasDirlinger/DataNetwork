#ifndef DSTAR_H
#define DSTAR_H

#include <stdint.h>

/* D-Star auf der Leitung */

#define DSTAR_CALLSIGN_LEN   8
#define DSTAR_SUFFIX_LEN     4
#define DSTAR_HEADER_LEN     41     /* 3 Flags + 4x8 Rufzeichen + 4 Suffix + CRC */
#define DSTAR_FRAME_LEN      12     /* 9 Byte AMBE + 3 Byte Slowdata */

/* DRTR Typ 33 - Nutzteil */
#define DR_TYPE_DSTAR        33

#define DS_KIND_HEADER       0
#define DS_KIND_VOICE        1
#define DS_KIND_LAST         2
#define DS_KIND_KEEPALIVE    3

/* Aufbau des Typs 33:
 *   0      Art (siehe oben)
 *   1      Modul (ASCII 'A'..'Z')
 *   2..3   Stream (big endian)
 *   4..15  12 Byte Nutzlast (AMBE + Slowdata), bei Kopf leer
 *   16..56 41 Byte D-Star-Kopf, nur bei Art 0
 */
#define DS_PAYLOAD_BASE      16

#endif
