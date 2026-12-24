/* ax25.h - minimaler AX.25-Connected-Mode-Server ueber AXUDP (RAW AX.25 + FCS) */
#ifndef AX25_H
#define AX25_H

#include <stdint.h>

typedef void (*ax25_session_cb)(int fd, const char *peer_call, void *user);

/* Startet den AXUDP-Listener (UDP-Port, AX.25-Ruf wie OE3MUC-10).
 * Liefert 0 bei Erfolg, -1 wenn Bind/Ruf ungueltig. */
int ax25_start(uint16_t port, const char *own_call,
               ax25_session_cb cb, void *user);
int ax25_active_sessions(void);

/* Ziel fuer UI-/Beacon-Frames (z.B. udphub) setzen und UI-Frame senden. */
int ax25_set_peer(const char *host, uint16_t port);
int ax25_send_ui(const char *dst_call, const char *payload);
void ax25_set_verbose(int on);

#endif
