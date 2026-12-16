/*
 * dproc.c - Solaris /proc process access
 *
 * This backend deliberately uses only procfs.  It does not open /dev/kmem
 * or use libkvm.
 */

/*
 * Copyright 1994 Purdue Research Foundation, West Lafayette, Indiana
 * 47907.  All rights reserved.
 *
 * Written by Victor A. Abell
 *
 * This software is not subject to any license of the American Telephone
 * and Telegraph Company or the Regents of the University of California.
 *
 * Permission is granted to anyone to use this software for any purpose on
 * any computer system, and to alter it and redistribute it freely, subject
 * to the following restrictions:
 *
 * 1. Neither the authors nor Purdue University are responsible for any
 *    consequences of the use of this software.
 *
 * 2. The origin of this software must not be misrepresented, either by
 *    explicit claim or by omission.  Credit to the authors and Purdue
 *    University must appear in documentation and sources.
 *
 * 3. Altered versions must be plainly marked as such, and must not be
 *    misrepresented as being the original software.
 *
 * 4. This notice may not be removed or altered.
 */


#define _STRUCTURED_PROC 1
#include <sys/procfs.h>

#include "common.h"

#include "dsock.h"

#include <limits.h>

#include <dirent.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <sys/sysmacros.h>
#include <sys/stat.h>


#define PROC_BASE "/proc"

static int read_psinfo(const char *path, psinfo_t *ps) {
    int fd, n;

    if ((fd = open(path, O_RDONLY)) < 0)
        return (1);
    n = (int)read(fd, ps, sizeof(*ps));
    (void)close(fd);
    return (n == (int)sizeof(*ps)) ? 0 : 1;
}

static int nm2id(char *nm, int *id) {
    char *ep;
    long v;

    if (!nm || !*nm)
        return (1);
    v = strtol(nm, &ep, 10);
    if (!ep || *ep || v < 0 || v > INT_MAX)
        return (1);
    *id = (int)v;
    return (0);
}

static void enter_path(struct lsof_context *ctx, enum lsof_fd_type fdt,
                       int fd, const char *path, const struct stat *st);

struct sun_sockaddr_un {
    unsigned short sun_family;
    char sun_path[108];
};

static void set_sockaddr(struct lfile *lf, int which, const void *p, size_t n,
                         char *unixpath, size_t unixpathlen) {
    const struct sockaddr *sa = (const struct sockaddr *)p;

    if (n < sizeof(sa_family_t))
        return;
    switch (sa->sa_family) {
    case AF_INET: {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)p;
        if (n < sizeof(*sin))
            return;
        lf->li[which].af = AF_INET;
        lf->li[which].p = ntohs(sin->sin_port);
        lf->li[which].ia.a4 = sin->sin_addr;
        break;
    }
    case AF_INET6: {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)p;
        if (n < sizeof(*sin6))
            return;
        lf->li[which].af = AF_INET6;
        lf->li[which].p = ntohs(sin6->sin6_port);
        lf->li[which].ia.a6 = sin6->sin6_addr;
        break;
    }
    case AF_UNIX: {
        const struct sun_sockaddr_un *unp = (const struct sun_sockaddr_un *)p;
        size_t l;

        lf->li[which].af = AF_UNIX;
        if (n <= offsetof(struct sun_sockaddr_un, sun_path))
            break;
        l = n - offsetof(struct sun_sockaddr_un, sun_path);
        if (l >= sizeof(unp->sun_path))
            l = sizeof(unp->sun_path) - 1;
        if (unixpath && unixpathlen && l && unp->sun_path[0]) {
            if (l >= unixpathlen)
                l = unixpathlen - 1;
            memcpy(unixpath, unp->sun_path, l);
            unixpath[l] = '\0';
        }
        break;
    }
    default:
        break;
    }
}

#if !defined(PR_FDINFO_LEN_MAX)
#    define PR_FDINFO_LEN_MAX (sizeof(prfdinfo_t) + 4 * MAXPATHLEN + 8192)
#endif

static void set_lock_from_proc(const char *path, struct lfile *lf,
                               int locktype, SZOFFTYPE size) {
    struct flock fl;
    int fd;

    if (locktype == F_UNLCK)
        return;
    if (locktype == F_RDLCK)
        lf->lock = LSOF_LOCK_READ_FULL;
    else
        lf->lock = LSOF_LOCK_WRITE_FULL;
    if ((fd = open(path, O_RDONLY)) < 0)
        return;
    (void)memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    if (fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type != F_UNLCK) {
        int full = (fl.l_start == 0 &&
                    (fl.l_len == 0 || fl.l_len >= (off_t)size));
        if (fl.l_type == F_RDLCK)
            lf->lock = full ? LSOF_LOCK_READ_FULL : LSOF_LOCK_READ_PARTIAL;
        else if (fl.l_type == F_WRLCK)
            lf->lock = full ? LSOF_LOCK_WRITE_FULL : LSOF_LOCK_WRITE_PARTIAL;
    }
    (void)close(fd);
}

struct sun_sockopts {
    int have;
    unsigned int opt;
    int ltm;
    int qlim;
    unsigned long rbsz, sbsz;
};

/*
 * fdinfo reports socket options as PR_SO_* bits, not SO_* bits.  Convert the
 * bits that have a stable SO_* counterpart before storing them in lfile.
 */
static unsigned int fdinfo_socket_options(uint32_t bits) {
    unsigned int options = 0;

#if defined(PR_SO_DEBUG) && defined(SO_DEBUG)
    if (bits & PR_SO_DEBUG)
        options |= SO_DEBUG;
#endif
#if defined(PR_SO_REUSEADDR) && defined(SO_REUSEADDR)
    if (bits & PR_SO_REUSEADDR)
        options |= SO_REUSEADDR;
#endif
#if defined(PR_SO_REUSEPORT) && defined(SO_REUSEPORT)
    if (bits & PR_SO_REUSEPORT)
        options |= SO_REUSEPORT;
#endif
#if defined(PR_SO_KEEPALIVE) && defined(SO_KEEPALIVE)
    if (bits & PR_SO_KEEPALIVE)
        options |= SO_KEEPALIVE;
#endif
#if defined(PR_SO_DONTROUTE) && defined(SO_DONTROUTE)
    if (bits & PR_SO_DONTROUTE)
        options |= SO_DONTROUTE;
#endif
#if defined(PR_SO_BROADCAST) && defined(SO_BROADCAST)
    if (bits & PR_SO_BROADCAST)
        options |= SO_BROADCAST;
#endif
#if defined(PR_SO_OOBINLINE) && defined(SO_OOBINLINE)
    if (bits & PR_SO_OOBINLINE)
        options |= SO_OOBINLINE;
#endif
#if defined(PR_SO_DGRAM_ERRIND) && defined(SO_DGRAM_ERRIND)
    if (bits & PR_SO_DGRAM_ERRIND)
        options |= SO_DGRAM_ERRIND;
#endif
    return (options);
}

static int read_fdinfo(const char *p, prfdinfo_t *fi, int *socktype,
                       char *path, size_t pathlen, unsigned char *sn,
                       size_t *snl, unsigned char *pn, size_t *pnl,
                       struct sun_sockopts *so) {
    int fd, n;
    size_t off;

    *snl = *pnl = 0;
    path[0] = '\0';
    memset(so, 0, sizeof(*so));
    if ((fd = open(p, O_RDONLY)) < 0)
        return (1);
    n = (int)read(fd, fi, PR_FDINFO_LEN_MAX);
    (void)close(fd);
    if (n < (int)offsetof(prfdinfo_t, pr_misc))
        return (1);
    *socktype = -1;
    /*
     * prfdinfo_t ends with a variable array of pr_misc_header_t records.
     * Use the system layout and misc types instead of hard-coded offsets.
     */
    off = offsetof(prfdinfo_t, pr_misc);
    while (off + sizeof(pr_misc_header_t) <= (size_t)n) {
        pr_misc_header_t mh;
        unsigned char *data;
        size_t dlen, adv;

        memcpy(&mh, &fi->pr_misc[off - offsetof(prfdinfo_t, pr_misc)],
               sizeof(mh));
        if (mh.pr_misc_size < sizeof(mh) || off + mh.pr_misc_size > (size_t)n)
            break;
        data = &fi->pr_misc[off - offsetof(prfdinfo_t, pr_misc)] +
               sizeof(mh);
        dlen = mh.pr_misc_size - sizeof(mh);
        switch (mh.pr_misc_type) {
        case PR_PATHNAME:
            if (dlen && pathlen) {
                size_t l = dlen < pathlen - 1 ? dlen : pathlen - 1;
                memcpy(path, data, l);
                path[l] = '\0';
            }
            break;
        case PR_SOCKETNAME:
            if (dlen <= 256) {
                memcpy(sn, data, dlen);
                *snl = dlen;
            }
            break;
        case PR_PEERSOCKNAME:
            if (dlen <= 256) {
                memcpy(pn, data, dlen);
                *pnl = dlen;
            }
            break;
        case PR_SOCKOPT_TYPE:
            if (dlen >= sizeof(uint_t)) {
                uint_t st;
                memcpy(&st, data, sizeof(st));
                *socktype = (int)st;
            }
            break;
        case PR_SOCKOPT_TCP_CONGESTION:
            *socktype = SOCK_STREAM;
            break;
        case PR_SOCKOPTS_BOOL_OPTS:
            if (dlen >= sizeof(uint32_t)) {
                uint32_t o;
                memcpy(&o, data, sizeof(o));
                so->opt = fdinfo_socket_options(o);
                so->have = 1;
            }
            break;
        case PR_SOCKOPT_LINGER:
            if (dlen >= sizeof(struct linger)) {
                struct linger l;
                memcpy(&l, data, sizeof(l));
                so->ltm = (int)l.l_linger;
#if defined(SO_LINGER)
                if (l.l_onoff)
                    so->opt |= SO_LINGER;
#endif
                so->have = 1;
            }
            break;
        case PR_SOCKOPT_SNDBUF:
            if (dlen >= sizeof(int)) {
                int v;
                memcpy(&v, data, sizeof(v));
                so->sbsz = (unsigned long)v;
                so->have = 1;
            }
            break;
        case PR_SOCKOPT_RCVBUF:
            if (dlen >= sizeof(int)) {
                int v;
                memcpy(&v, data, sizeof(v));
                so->rbsz = (unsigned long)v;
                so->have = 1;
            }
            break;
#if defined(PR_SOCKOPT_LISTENQLIMIT)
        case PR_SOCKOPT_LISTENQLIMIT:
            if (dlen >= sizeof(int)) {
                int v;
                memcpy(&v, data, sizeof(v));
                so->qlim = (int)v;
                so->have = 1;
            }
            break;
#endif
        default:
            break;
        }
        adv = (mh.pr_misc_size + 3) & ~3U;
        if (adv < mh.pr_misc_size || off + adv > (size_t)n)
            break;
        off += adv;
    }
    return (0);
}

static int state_selected(struct lsof_context *ctx, struct lfile *lf) {
#if defined(HASTCPUDPSTATE)
    int i, n, off;
    int tx = (lf->lts.type == 1);
    unsigned char *inc = tx ? UdpStI : TcpStI;
    unsigned char *exc = tx ? UdpStX : TcpStX;
    int inn = tx ? UdpStIn : TcpStIn;
    int excn = tx ? UdpStXn : TcpStXn;

    if (!inn && !excn)
        return (1);
    if (lf->lts.type < 0)
        return (1);
    if (lf->lts.type == 0) {
        if (lf->lts.state.i == INT_MIN)
            return (0);
        i = lf->lts.state.i;
        off = TcpStOff;
        n = TcpNstates;
    } else {
        if (lf->lts.state.ui == (unsigned)-1)
            return (0);
        i = (int)lf->lts.state.ui;
        off = UdpStOff;
        n = UdpNstates;
    }
    i += off;
    if (i < 0 || i >= n)
        return (0);
    if (exc && exc[i])
        return (0);
    if (inn) {
        if (!inc || !inc[i])
            return (0);
        inc[i] = 2;
    }
    return (1);
#else
    (void)ctx;
    (void)lf;
    return (1);
#endif
}

static void process_fdinfo(struct lsof_context *ctx, int pid, int fd,
                           const char *fdpath, const char *fipath,
                           const char *pathpath) {
    char nm[MAXPATHLEN + 1], path[MAXPATHLEN + 1];
    char unixpath[MAXPATHLEN + 1];
    unsigned char sock[256], peer[256];
    size_t sl, pl;
    unsigned char fbuf[PR_FDINFO_LEN_MAX];
    prfdinfo_t *fi = (prfdinfo_t *)fbuf;
    struct stat st;
    ssize_t r;
    int has_sock, has_peer;
    int sock_type;
    struct sun_sockopts so;

    if (read_fdinfo(fipath, fi, &sock_type, path, sizeof(path), sock, &sl,
                    peer, &pl, &so))
        return;
    has_sock = has_peer = 0;
    unixpath[0] = '\0';

    if (stat(fdpath, &st) != 0) {
        memset(&st, 0, sizeof(st));
        st.st_mode = fi->pr_mode;
        st.st_ino = (ino_t)fi->pr_ino;
        st.st_size = (off_t)fi->pr_size;
        st.st_nlink = 1;
        st.st_dev = (dev_t)(((uint64_t)fi->pr_major << 18) | fi->pr_minor);
        st.st_rdev = (dev_t)(((uint64_t)fi->pr_rmajor << 18) | fi->pr_rminor);
    }

    if (path[0])
        (void)snprintf(nm, sizeof(nm), "%s", path);
    else {
        r = readlink(pathpath, nm, sizeof(nm) - 1);
        if (r < 0)
            nm[0] = '\0';
        else
            nm[r] = '\0';
    }
    enter_path(ctx, LSOF_FD_NUMERIC, fd, nm[0] ? nm : fdpath, &st);
    if (!Lf)
        return;

    if (fi->pr_offset >= 0) {
        Lf->off = (SZOFFTYPE)fi->pr_offset;
        Lf->off_def = 1;
    }
    switch (fi->pr_fileflags & O_ACCMODE) {
    case O_RDONLY:
        Lf->access = LSOF_FILE_ACCESS_READ;
        break;
    case O_WRONLY:
        Lf->access = LSOF_FILE_ACCESS_WRITE;
        break;
    default:
        Lf->access = LSOF_FILE_ACCESS_READ_WRITE;
        break;
    }

    if (fi->pr_locktype != F_UNLCK)
        set_lock_from_proc(nm[0] ? nm : fdpath, Lf, fi->pr_locktype,
                           (SZOFFTYPE)st.st_size);


    if ((fi->pr_mode & S_IFMT) == S_IFSOCK) {
        if (sl) {
            (void)set_sockaddr(Lf, 0, sock, sl, unixpath, sizeof(unixpath));
            has_sock = 1;
        }
        if (pl) {
            (void)set_sockaddr(Lf, 1, peer, pl, (char *)NULL, 0);
            has_peer = 1;
        }
        if (unixpath[0])
            enter_nm(ctx, unixpath);
        else if (Lf->nm) {
            free(Lf->nm);
            Lf->nm = (char *)NULL;
        }
        Lf->ntype = Ntype = N_REGLR;
        if (has_sock || has_peer) {
            switch (Lf->li[0].af) {
            case AF_INET:
                Lf->type = LSOF_FILE_IPV4;
                break;
            case AF_INET6:
                Lf->type = LSOF_FILE_IPV6;
                break;
            case AF_UNIX:
                Lf->type = LSOF_FILE_UNIX;
                break;
            default:
                Lf->type = LSOF_FILE_SOCKET;
                break;
            }
            if ((Lf->li[0].af == AF_INET || Lf->li[0].af == AF_INET6) &&
                sock_type == SOCK_STREAM) {
                (void)strncpy(Lf->iproto, "TCP", sizeof(Lf->iproto) - 1);
                Lf->iproto[sizeof(Lf->iproto) - 1] = '\0';
                Lf->inp_ty = 2;
                Lf->lts.type = 0;
            } else if ((Lf->li[0].af == AF_INET ||
                        Lf->li[0].af == AF_INET6) &&
                       sock_type == SOCK_DGRAM) {
                (void)strncpy(Lf->iproto, "UDP", sizeof(Lf->iproto) - 1);
                Lf->iproto[sizeof(Lf->iproto) - 1] = '\0';
                Lf->inp_ty = 2;
                Lf->lts.type = 1;
            } else if (Lf->li[0].af == AF_INET ||
                       Lf->li[0].af == AF_INET6) {
                (void)strncpy(Lf->iproto, "UDP", sizeof(Lf->iproto) - 1);
                Lf->iproto[sizeof(Lf->iproto) - 1] = '\0';
                Lf->inp_ty = 2;
                Lf->lts.type = 1;
            } else
                Lf->lts.type = 1;
            /*
             * The procfs fdinfo API does not expose TCP state.  Supplement
             * it from the userland MIB2 stream, keyed by PID and endpoints.
             */
            Lf->lts.state.i = INT_MIN;
            Lf->lts.state.ui = (unsigned)-1;
            if ((Lf->li[0].af == AF_INET || Lf->li[0].af == AF_INET6)) {
                const struct sun_sockstate *ss;
                const void *la = Lf->li[0].af == AF_INET
                                     ? (const void *)&Lf->li[0].ia.a4
                                     : (const void *)&Lf->li[0].ia.a6;
                const void *fa = (Lf->li[1].af == AF_INET)
                                     ? (const void *)&Lf->li[1].ia.a4
                                     : (Lf->li[1].af == AF_INET6)
                                           ? (const void *)&Lf->li[1].ia.a6
                                           : (const void *)NULL;
                ss = sun_sockstate_find(pid, Lf->li[0].af, la,
                                        (int)Lf->li[0].p, fa,
                                        (int)Lf->li[1].p);
                if (ss) {
                    if (Lf->lts.type == 0) {
                        Lf->lts.state.i = ss->state;
                        Lf->lts.rq = ss->rq;
                        Lf->lts.sq = ss->sq;
                        Lf->lts.rqs = Lf->lts.sqs = 1;
                        Lf->lts.rw = ss->rw;
                        Lf->lts.ww = ss->ww;
                        Lf->lts.rws = Lf->lts.wws = 1;
                    } else
                        Lf->lts.state.ui = (unsigned)ss->state;
                    if (ss->mss) {
                        Lf->lts.mss = ss->mss;
                        Lf->lts.msss = 1;
                    }
                }
            }
            if (so.have) {
                Lf->lts.opt = so.opt;
                Lf->lts.ltm = so.ltm;
                Lf->lts.qlim = so.qlim;
                Lf->lts.rbsz = so.rbsz;
                Lf->lts.sbsz = so.sbsz;
                Lf->lts.pqlens = Lf->lts.qlens = Lf->lts.qlims = 1;
                Lf->lts.rbszs = Lf->lts.sbszs = 1;
            }
            if (Selflags & SELNET) {
                int family_ok = !FnetTy ||
                                (FnetTy == 4 && Lf->li[0].af == AF_INET) ||
                                (FnetTy == 6 && Lf->li[0].af == AF_INET6);
                if (family_ok)
                    Lf->sf |= SELNET;
            }
            if (Selflags & SELUNX)
                Lf->sf |= SELUNX;
            if ((Selflags & SELNA) && Nwad) {
                unsigned char *la = (unsigned char *)NULL;
                unsigned char *fa = (unsigned char *)NULL;
                if (Lf->li[0].af == AF_INET)
                    la = (unsigned char *)&Lf->li[0].ia.a4;
                else if (Lf->li[0].af == AF_INET6)
                    la = (unsigned char *)&Lf->li[0].ia.a6;
                if (Lf->li[1].af == AF_INET)
                    fa = (unsigned char *)&Lf->li[1].ia.a4;
                else if (Lf->li[1].af == AF_INET6)
                    fa = (unsigned char *)&Lf->li[1].ia.a6;
                ent_inaddr(ctx, la, Lf->li[0].p, fa, Lf->li[1].p,
                           Lf->li[0].af ? Lf->li[0].af : Lf->li[1].af);
            }
        }
    }
    if (!state_selected(ctx, Lf))
        Lf->sf = 0;
    if (Lf && Lf->sf)
        link_lfile(ctx);
}


static void enter_path(struct lsof_context *ctx, enum lsof_fd_type fdt,
                       int fd, const char *path, const struct stat *st) {
    enum lsof_file_type ft;
    enum vtype vt;
    int ntype;

    alloc_lfile(ctx, fdt, fd);
    Lf->dev = st->st_dev;
    Lf->dev_def = 1;
    Lf->inode = (INODETYPE)st->st_ino;
    Lf->inp_ty = 1;
    Lf->nlink = (long)st->st_nlink;
    Lf->nlink_def = 1;
    Lf->sz = (SZOFFTYPE)st->st_size;
    Lf->sz_def = 1;
    Lf->access = LSOF_FILE_ACCESS_READ_WRITE;

    switch (st->st_mode & S_IFMT) {
    case S_IFREG:
        ft = LSOF_FILE_REGULAR;
        vt = VREG;
        ntype = N_REGLR;
        break;
    case S_IFDIR:
        ft = LSOF_FILE_DIR;
        vt = VDIR;
        ntype = N_REGLR;
        break;
    case S_IFCHR:
        ft = LSOF_FILE_CHAR;
        vt = VCHR;
        ntype = N_REGLR;
        Lf->rdev = st->st_rdev;
        Lf->rdev_def = 1;
        break;
    case S_IFBLK:
        ft = LSOF_FILE_BLOCK;
        vt = VBLK;
        ntype = N_REGLR;
        Lf->rdev = st->st_rdev;
        Lf->rdev_def = 1;
        break;
    case S_IFIFO:
        ft = LSOF_FILE_FIFO;
        vt = VFIFO;
        ntype = N_REGLR;
        break;
    case S_IFSOCK:
        ft = LSOF_FILE_SOCKET;
        vt = VSOCK;
        ntype = N_REGLR;
        break;
    default:
        ft = LSOF_FILE_UNKNOWN_STAT;
        vt = VNON;
        ntype = N_REGLR;
        break;
    }

    Lf->type = ft;
    Lf->ntype = Ntype = ntype;
    if (path && *path) {
        if (Sfile && is_file_named(ctx, (char *)path, Ntype, vt, 1))
            Lf->sf |= SELNM;
        enter_nm(ctx, (char *)path);
    } else
        enter_nm(ctx, "(unknown)");
}

static void process_path(struct lsof_context *ctx, int pid,
                         enum lsof_fd_type fdt, int fd, const char *procpath,
                         const char *pathpath) {
    char nm[MAXPATHLEN + 1];
    struct stat st;
    ssize_t n;

    n = readlink(pathpath, nm, sizeof(nm) - 1);
    if (n < 0)
        nm[0] = '\0';
    else
        nm[n] = '\0';

    /*
     * stat() on /proc/<pid>/fd/<n> returns the underlying file, including
     * deleted ZFS files.  For cwd/root/exe, stat the procfs symlink itself.
     */
    if (stat(procpath, &st) != 0) {
        if (!nm[0])
            return;
        if (stat(nm, &st) != 0)
            return;
    }
    enter_path(ctx, fdt, fd, nm[0] ? nm : procpath, &st);
    if (Lf && Lf->sf)
        link_lfile(ctx);
}

#if defined(HASZONES)
#    if !defined(ZONENAME_MAX)
#        define ZONENAME_MAX 64
#    endif

static int hash_zn(char *zn) {
    size_t i, l;
    int h;

    if (!zn || !(l = strlen(zn)))
        return (0);
    if (l == 1)
        return ((int)*zn & (HASHZONE - 1));
    for (i = h = 0; i < l - 1; i++)
        h ^= ((int)zn[i] * (int)zn[i + 1]) << ((i * 3) % 13);
    return (h & (HASHZONE - 1));
}

int enter_zone_arg(struct lsof_context *ctx, char *zn) {
    int zh;
    znhash_t *zp, *zpn;

    if (!zn || !*zn)
        return (1);
    if (!ZoneArg) {
        if (!(ZoneArg = (znhash_t **)calloc(HASHZONE, sizeof(znhash_t *)))) {
            (void)fprintf(stderr, "%s: no space for zone arg hash\n", Pn);
            Error(ctx);
        }
    }
    zh = hash_zn(zn);
    for (zp = ZoneArg[zh]; zp; zp = zp->next) {
        if (!strcmp(zp->zn, zn))
            break;
    }
    if (zp) {
        if (!Fwarn)
            (void)fprintf(stderr, "%s: duplicate zone name: %s\n", Pn, zn);
        return (1);
    }
    if (!(zpn = (znhash_t *)malloc(sizeof(znhash_t)))) {
        (void)fprintf(stderr, "%s: no space for zone: %s\n", Pn, zn);
        Error(ctx);
    }
    zpn->zn = zn;
    zpn->f = 0;
    zpn->next = ZoneArg[zh];
    ZoneArg[zh] = zpn;
    return (0);
}
#endif /* defined(HASZONES) */

void gather_proc_info(struct lsof_context *ctx) {
    DIR *pd, *fdd;

    struct dirent *dp, *fdp;
    psinfo_t ps;
    char path[MAXPATHLEN + 1];
    char fdpath[MAXPATHLEN + 64];
    char pspath[MAXPATHLEN + 1];
    int pid;
#if defined(HASZONES)
    char znbuf[ZONENAME_MAX + 1];
    char *zn;
    int zh;
    znhash_t *zp;
#endif

    (void)sun_sockstate_load();

    if (!(pd = opendir(PROC_BASE))) {
        (void)fprintf(stderr, "%s: can't open %s: %s\n", Pn, PROC_BASE,
                      strerror(errno));
        Error(ctx);
    }

    while ((dp = readdir(pd))) {
        short pss, sf;

        if (nm2id(dp->d_name, &pid))
            continue;
        (void)snpf(pspath, sizeof(pspath), "%s/%d/psinfo", PROC_BASE, pid);
        if (read_psinfo(pspath, &ps))
            continue;

#if defined(HASZONES)
        zn = (char *)NULL;
        znbuf[0] = '\0';
        {
            int zl = getzonenamebyid(ps.pr_zoneid, znbuf, sizeof(znbuf));
            if (zl > 0 && (size_t)zl < sizeof(znbuf))
                zn = znbuf;
        }
        if (ZoneArg) {
            if (!zn)
                continue;
            zh = hash_zn(zn);
            for (zp = ZoneArg[zh]; zp; zp = zp->next) {
                if (!strcmp(zn, zp->zn))
                    break;
            }
            if (!zp)
                continue;
            zp->f = 1;
        }
#endif

        if (is_proc_excl(ctx, pid, (int)ps.pr_pgid, (UID_ARG)ps.pr_uid, &pss,
                         &sf) ||
            is_cmd_excl(ctx, ps.pr_fname, &pss, &sf))
            continue;

        alloc_lproc(ctx, pid, (int)ps.pr_pgid, (int)ps.pr_ppid,
                    (UID_ARG)ps.pr_euid, ps.pr_fname, (int)pss, (int)sf);
#if defined(HASZONES)
        if (zn) {
            Lp->zn = mkstrcpy(zn, (MALLOC_S *)NULL);
            if (ZoneArg) {
                Lp->pss |= PS_PRI;
                Lp->sf |= SELZONE;
            }
        }
#endif
        Plf = (struct lfile *)NULL;

        (void)snpf(path, sizeof(path), "%s/%d/cwd", PROC_BASE, pid);
        (void)snpf(pspath, sizeof(pspath), "%s/%d/path/cwd", PROC_BASE, pid);
        process_path(ctx, pid, LSOF_FD_CWD, -1, path, pspath);

        (void)snpf(path, sizeof(path), "%s/%d/root", PROC_BASE, pid);
        (void)snpf(pspath, sizeof(pspath), "%s/%d/path/root", PROC_BASE, pid);
        process_path(ctx, pid, LSOF_FD_ROOT_DIR, -1, path, pspath);

        (void)snpf(path, sizeof(path), "%s/%d/path/a.out", PROC_BASE, pid);
        process_path(ctx, pid, LSOF_FD_PROGRAM_TEXT, -1, path, path);

        (void)snpf(path, sizeof(path), "%s/%d/fd", PROC_BASE, pid);
        if (!(fdd = opendir(path)))
            continue;
        while ((fdp = readdir(fdd))) {
            int fd;

            if (nm2id(fdp->d_name, &fd))
                continue;
            (void)snpf(fdpath, sizeof(fdpath), "%s/%s", path, fdp->d_name);
            (void)snpf(pspath, sizeof(pspath), "%s/%d/fdinfo/%d", PROC_BASE,
                       pid, fd);
            {
                char rpath[MAXPATHLEN + 1];
                (void)snpf(rpath, sizeof(rpath), "%s/%d/path/%d", PROC_BASE,
                           pid, fd);
                process_fdinfo(ctx, pid, fd, fdpath, pspath, rpath);
            }
        }
        (void)closedir(fdd);
    }
    (void)closedir(pd);
    sun_sockstate_free();
}
