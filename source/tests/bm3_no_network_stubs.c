#include "diag_link.h"
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>

volatile sig_atomic_t diag_running = 1;

static void forbidden(void) {
    fputs("FAIL: Offline mode attempted a diagnostic operation!\n", stderr);
    abort();
}

void diag_link_signals(void) {
    forbidden();
}

void diag_link_init(struct diag_link *link,
                    const struct diag_link_cfg *cfg) {
    forbidden();
}

int diag_link_reserve_oneshot(struct diag_link *link) {
    forbidden();
    return 0;
}

int diag_link_up(struct diag_link *link) {
    forbidden();
    return 0;
}

void diag_link_close(struct diag_link *link) {
    forbidden();
}

int diag_link_request(struct diag_link *link, unsigned ecu,
                      const unsigned char *uds, unsigned n,
                      const unsigned char *prefix, unsigned pn,
                      unsigned char *reply, unsigned cap,
                      unsigned timeout_ms, unsigned *negative) {
    forbidden();
    return -1;
}

/*
 * Offline CLI has no diagnostic transport.
 * Report MOST to prevent accidental live S55 identification.
 */
struct diag_link;

int diag_link_on_most(const struct diag_link *link)
{
    (void)link;
    return 1;
}
