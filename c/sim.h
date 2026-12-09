/* Fake GSM SIM card (GSM 11.11 command level) for the T369 emulator. */
#ifndef T369_SIM_H
#define T369_SIM_H
#include <stdint.h>

typedef struct sim_card sim_card;

sim_card *sim_create(void);
void sim_destroy(sim_card *s);
/* Answer-to-reset bytes; returns the length. */
int sim_atr(sim_card *s, uint8_t *atr, int max);
/* Runs one command: hdr = CLA INS P1 P2 P3, data = P3 bytes sent to the card (or NULL).
 * Writes response data to out (up to 256 bytes) and its length to *outlen.
 * Returns the status word SW1 SW2. */
uint16_t sim_command(sim_card *s, const uint8_t hdr[5], const uint8_t *data, uint8_t *out, int *outlen);
/* Number of commands answered, and the last few for diagnostics. */
unsigned sim_count(const sim_card *s);

#endif
