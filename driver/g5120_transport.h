/* g5120_transport.h — transport/capture API implemented by g5120_transport.c
 * (built from the hardened cprobe tool with -DG5120_LIB). */
#pragma once
#include <stdint.h>

#define G5120_T_W 64
#define G5120_T_H 80
#define G5120_T_PIX (G5120_T_W * G5120_T_H)

int  g5120_lib_open (const char *spidev, const char *gpiochip, int line);
void g5120_lib_close (void);
int  g5120_lib_selftest (void);
/* Handshake + d4 + arm + finger event + 0x20 + frame (with retries).
 * Blocks until the finger is detected or the internal 60 s timeout. */
int  g5120_lib_capture (const char *psk_path, uint8_t *pix_out);
int  g5120_lib_capture_dual (const char *psk_path, uint8_t *pix_a, uint8_t *pix_b);
/* State query on open, with D5 recovery fallback. Returns 0 when the EC answers. */
int  g5120_lib_health (void);
int  g5120_lib_warm (const char *psk_path);
int  g5120_lib_warm_light (void);
void g5120_lib_session_invalidate (void);
void g5120_lib_set_keepalive (int ms);
void g5120_lib_set_touch_timeout (int seconds);
/* Aborts an in-flight capture from another thread (fprintd cancel). */
void g5120_lib_cancel (void);
