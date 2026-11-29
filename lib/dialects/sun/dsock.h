/*
 * dsock.h - Solaris/illumos MIB2 socket state lookup
 */

#if !defined(SOLARIS_DSOCK_H)
#    define SOLARIS_DSOCK_H 1

#    include <stdint.h>

struct sun_sockstate {
    int family;
    int type;
    uint32_t pid;
    uint16_t lport;
    uint16_t fport;
    unsigned char laddr[16];
    unsigned char faddr[16];
    int state;
    unsigned long rq, sq, rw, ww, mss;
};

int sun_sockstate_load(void);
void sun_sockstate_free(void);
const struct sun_sockstate *sun_sockstate_find(int pid, int family,
                                                const void *laddr, int lport,
                                                const void *faddr, int fport);

#endif /* SOLARIS_DSOCK_H */
