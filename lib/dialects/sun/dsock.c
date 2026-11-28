/*
 * dsock.c - Solaris/illumos MIB2 socket state lookup
 *
 * This is a small, self-contained consumer of the userland MIB2 interface
 * exported by /dev/arp.  It does not read kernel memory and does not depend
 * on kernel linker symbols.
 */

#include <sys/types.h>
#include <sys/stream.h>
#include <sys/socket.h>
#include <sys/tihdr.h>
#include <stropts.h>
#include <inet/mib2.h>
#include <inet/tcp.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include "dsock.h"

/*
 * A few older Solaris headers do not publish the table names.  Keep local
 * values only as a fallback; when the header defines them, the header wins.
 */
#if !defined(MIB2_TCP_CONN)
#    define MIB2_TCP_CONN 13
#endif
#if !defined(MIB2_TCP6_CONN)
#    define MIB2_TCP6_CONN 14
#endif
#if !defined(MIB2_UDP_ENTRY)
#    define MIB2_UDP_ENTRY 5
#endif
#if !defined(MIB2_UDP6_ENTRY)
#    define MIB2_UDP6_ENTRY 6
#endif

struct mib_table {
    struct mib_table *next;
    int level;
    int name;
    size_t length;
    unsigned char *data;
};

static struct sun_sockstate *SocketStates;
static size_t SocketStateCount;
static size_t SocketStateCapacity;

static void release_tables(struct mib_table *table) {
    while (table) {
        struct mib_table *next = table->next;

        free(table->data);
        free(table);
        table = next;
    }
}

static int open_mib_stream(void) {
    int fd;

    fd = open("/dev/arp", O_RDWR);
    if (fd < 0)
        return (-1);
    if (ioctl(fd, I_PUSH, "tcp") < 0 || ioctl(fd, I_PUSH, "udp") < 0 ||
        ioctl(fd, I_PUSH, "icmp") < 0) {
        (void)close(fd);
        return (-1);
    }
    return (fd);
}

/*
 * Read one MIB snapshot.  The stream returns a sequence of option-management
 * acknowledgements, each followed by one table payload.
 */
static struct mib_table *read_mib_stream(int fd) {
    unsigned char control[1024];
    struct strbuf control_buf;
    struct strbuf data_buf;
    struct T_optmgmt_req *request;
    struct T_optmgmt_ack *ack;
    struct T_error_ack *error_ack;
    struct opthdr *header;
    struct mib_table *first = NULL;
    struct mib_table *last = NULL;
    struct mib_table *table;
    int flags;
    int n;

    memset(control, 0, sizeof(control));
    request = (struct T_optmgmt_req *)control;
    request->PRIM_type = T_SVR4_OPTMGMT_REQ;
    request->OPT_offset = sizeof(*request);
    request->OPT_length = sizeof(struct opthdr);
    request->MGMT_flags = T_CURRENT;
    header = (struct opthdr *)&request[1];
    header->level = EXPER_IP_AND_ALL_IRES;
    header->name = 0;
    header->len = 1;

    control_buf.buf = (char *)control;
    control_buf.len = request->OPT_offset + request->OPT_length;
    control_buf.maxlen = sizeof(control);
    if (putmsg(fd, &control_buf, (struct strbuf *)NULL, 0) < 0)
        return ((struct mib_table *)NULL);

    for (;;) {
        control_buf.len = 0;
        flags = 0;
        n = getmsg(fd, &control_buf, (struct strbuf *)NULL, &flags);
        if (n < 0 || control_buf.len < sizeof(*ack))
            break;

        ack = (struct T_optmgmt_ack *)control;
        error_ack = (struct T_error_ack *)control;
        if (ack->PRIM_type == T_ERROR_ACK) {
            if (control_buf.len >= sizeof(*error_ack) &&
                error_ack->TLI_error == TSYSERR)
                errno = error_ack->UNIX_error;
            break;
        }
        if (ack->PRIM_type != T_OPTMGMT_ACK ||
            ack->MGMT_flags != T_SUCCESS)
            break;

        header = (struct opthdr *)&ack[1];
        if (header->len == 0)
            break;

        table = (struct mib_table *)calloc(1, sizeof(*table));
        if (!table)
            break;
        table->level = header->level;
        table->name = header->name;
        table->length = (size_t)header->len;
        table->data = (unsigned char *)malloc(table->length);
        if (!table->data) {
            free(table);
            break;
        }

        data_buf.buf = (char *)table->data;
        data_buf.len = 0;
        data_buf.maxlen = header->len;
        if (getmsg(fd, (struct strbuf *)NULL, &data_buf, &flags) < 0) {
            free(table->data);
            free(table);
            break;
        }

        if (last)
            last->next = table;
        else
            first = table;
        last = table;
    }
    return (first);
}

static void append_state(int family, int type, uint32_t pid, const void *local,
                         int local_port, const void *foreign, int foreign_port,
                         int state, unsigned long rq, unsigned long sq,
                         unsigned long rw, unsigned long ww, unsigned long mss) {
    struct sun_sockstate *entry;

    if (SocketStateCount == SocketStateCapacity) {
        size_t capacity = SocketStateCapacity ? SocketStateCapacity * 2 : 32;
        struct sun_sockstate *grown;

        grown = (struct sun_sockstate *)realloc(
            SocketStates, capacity * sizeof(*grown));
        if (!grown)
            return;
        SocketStates = grown;
        SocketStateCapacity = capacity;
    }

    entry = &SocketStates[SocketStateCount++];
    memset(entry, 0, sizeof(*entry));
    entry->family = family;
    entry->type = type;
    entry->pid = pid;
    entry->lport = (uint16_t)local_port;
    entry->fport = (uint16_t)foreign_port;
    entry->state = state;
    entry->rq = rq;
    entry->sq = sq;
    entry->rw = rw;
    entry->ww = ww;
    entry->mss = mss;
    if (local)
        memcpy(entry->laddr, local, family == AF_INET ? 4 : 16);
    if (foreign)
        memcpy(entry->faddr, foreign, family == AF_INET ? 4 : 16);
}

static int udp_tpi_state(int mib_state) {
    switch (mib_state) {
    case MIB2_UDP_unbound:
        return (TS_UNBND);
    case MIB2_UDP_idle:
        return (TS_IDLE);
    case MIB2_UDP_connected:
        return (TS_DATA_XFER);
    default:
        return (mib_state);
    }
}

static void read_tcp_table(const struct mib_table *table) {
    size_t offset;

    for (offset = 0;
         offset + sizeof(mib2_tcpConnEntry_t) <= table->length;
         offset += sizeof(mib2_tcpConnEntry_t)) {
        mib2_tcpConnEntry_t entry;

        memcpy(&entry, table->data + offset, sizeof(entry));
        append_state(AF_INET, SOCK_STREAM, entry.tcpConnCreationProcess,
                     &entry.tcpConnLocalAddress, entry.tcpConnLocalPort,
                     &entry.tcpConnRemAddress, entry.tcpConnRemPort,
                     entry.tcpConnEntryInfo.ce_state,
                     (unsigned long)(entry.tcpConnEntryInfo.ce_rnxt -
                                     entry.tcpConnEntryInfo.ce_rack),
                     (unsigned long)(entry.tcpConnEntryInfo.ce_snxt -
                                     entry.tcpConnEntryInfo.ce_suna),
                     (unsigned long)entry.tcpConnEntryInfo.ce_rwnd,
                     (unsigned long)entry.tcpConnEntryInfo.ce_swnd,
                     (unsigned long)entry.tcpConnEntryInfo.ce_mss);
    }
}

static void read_tcp6_table(const struct mib_table *table) {
    size_t offset;

    for (offset = 0;
         offset + sizeof(mib2_tcp6ConnEntry_t) <= table->length;
         offset += sizeof(mib2_tcp6ConnEntry_t)) {
        mib2_tcp6ConnEntry_t entry;

        memcpy(&entry, table->data + offset, sizeof(entry));
        append_state(AF_INET6, SOCK_STREAM, entry.tcp6ConnCreationProcess,
                     &entry.tcp6ConnLocalAddress, entry.tcp6ConnLocalPort,
                     &entry.tcp6ConnRemAddress, entry.tcp6ConnRemPort,
                     entry.tcp6ConnEntryInfo.ce_state,
                     (unsigned long)(entry.tcp6ConnEntryInfo.ce_rnxt -
                                     entry.tcp6ConnEntryInfo.ce_rack),
                     (unsigned long)(entry.tcp6ConnEntryInfo.ce_snxt -
                                     entry.tcp6ConnEntryInfo.ce_suna),
                     (unsigned long)entry.tcp6ConnEntryInfo.ce_rwnd,
                     (unsigned long)entry.tcp6ConnEntryInfo.ce_swnd,
                     (unsigned long)entry.tcp6ConnEntryInfo.ce_mss);
    }
}

static void read_udp_table(const struct mib_table *table) {
    size_t offset;

    for (offset = 0; offset + sizeof(mib2_udpEntry_t) <= table->length;
         offset += sizeof(mib2_udpEntry_t)) {
        mib2_udpEntry_t entry;

        memcpy(&entry, table->data + offset, sizeof(entry));
        append_state(AF_INET, SOCK_DGRAM, entry.udpCreationProcess,
                     &entry.udpLocalAddress, entry.udpLocalPort,
                     &entry.udpEntryInfo.ue_RemoteAddress,
                     entry.udpEntryInfo.ue_RemotePort,
                     udp_tpi_state(entry.udpEntryInfo.ue_state), 0, 0, 0, 0, 0);
    }
}

static void read_udp6_table(const struct mib_table *table) {
    size_t offset;

    for (offset = 0; offset + sizeof(mib2_udp6Entry_t) <= table->length;
         offset += sizeof(mib2_udp6Entry_t)) {
        mib2_udp6Entry_t entry;

        memcpy(&entry, table->data + offset, sizeof(entry));
        append_state(AF_INET6, SOCK_DGRAM, entry.udp6CreationProcess,
                     &entry.udp6LocalAddress, entry.udp6LocalPort,
                     &entry.udp6EntryInfo.ue_RemoteAddress,
                     entry.udp6EntryInfo.ue_RemotePort,
                     udp_tpi_state(entry.udp6EntryInfo.ue_state), 0, 0, 0, 0,
                     0);
    }
}

static void consume_table(const struct mib_table *table) {
    if (table->level == MIB2_TCP && table->name == MIB2_TCP_CONN)
        read_tcp_table(table);
    else if (table->level == MIB2_TCP6 && table->name == MIB2_TCP6_CONN)
        read_tcp6_table(table);
    else if (table->level == MIB2_UDP && table->name == MIB2_UDP_ENTRY)
        read_udp_table(table);
    else if (table->level == MIB2_UDP6 && table->name == MIB2_UDP6_ENTRY)
        read_udp6_table(table);
}

int sun_sockstate_load(void) {
    struct mib_table *tables;
    struct mib_table *table;
    int fd;

    sun_sockstate_free();
    fd = open_mib_stream();
    if (fd < 0)
        return (1);

    tables = read_mib_stream(fd);
    (void)close(fd);
    for (table = tables; table; table = table->next)
        consume_table(table);
    release_tables(tables);
    return (0);
}

void sun_sockstate_free(void) {
    free(SocketStates);
    SocketStates = (struct sun_sockstate *)NULL;
    SocketStateCount = SocketStateCapacity = 0;
}

static int same_address(const unsigned char *a, const unsigned char *b,
                        int family) {
    return (memcmp(a, b, family == AF_INET ? 4 : 16) == 0);
}

static int endpoint_matches(const struct sun_sockstate *entry, int family,
                            const void *local, int local_port,
                            const void *foreign, int foreign_port) {
    if (entry->family != family || entry->lport != (uint16_t)local_port)
        return (0);
    if (local && entry->laddr[0] &&
        !same_address(entry->laddr, (const unsigned char *)local, family))
        return (0);
    if (foreign && foreign_port) {
        if (!entry->fport || entry->fport != (uint16_t)foreign_port ||
            !same_address(entry->faddr, (const unsigned char *)foreign,
                          family))
            return (0);
    }
    return (1);
}

const struct sun_sockstate *sun_sockstate_find(int pid, int family,
                                                const void *local, int local_port,
                                                const void *foreign,
                                                int foreign_port) {
    const struct sun_sockstate *fallback = NULL;
    size_t i;

    for (i = 0; i < SocketStateCount; i++) {
        const struct sun_sockstate *entry = &SocketStates[i];

        if (!endpoint_matches(entry, family, local, local_port, foreign,
                              foreign_port))
            continue;
        if (!entry->pid || !pid || entry->pid == (uint32_t)pid)
            return (entry);
        if (!fallback)
            fallback = entry;
    }
    return (fallback);
}
