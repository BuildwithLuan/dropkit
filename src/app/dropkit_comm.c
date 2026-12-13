/* dropkit-comm - communication process for DropKit (QNX only).
 *
 * Owns /dev/dropkit and forwards every write (command) and read (status) to
 * the controller over QNX message passing (name_open("dropkit-ctl") +
 * MsgSend). The controller keeps all validation (sequence/age envelope,
 * drug limits, state checks); this process only carries bytes. If it crashes
 * or is restarted, the control loop in dropkitd keeps running untouched:
 * the command path is a separate address space.
 *
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. */
#include "dk_plat.h"
#include "dk_msg.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

static int coid = -1;
static unsigned long long fwd_ok, fwd_err;

/* MsgSend to the controller, reconnecting once if the controller restarted. */
static int to_ctrl(const dk_msg_t *m, dk_reply_t *r, size_t rlen)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (coid == -1 && (coid = name_open(DK_CTL_NAME, 0)) == -1) return EHOSTDOWN;
        /* bounded wait: a controller that stops answering must not hang the writer */
        uint64_t tmo = 200000000ull;   /* 200 ms */
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &tmo, NULL);
        if (MsgSend(coid, m, sizeof *m, r, rlen) != -1) return 0;
        int e = errno;
        if (e == ETIMEDOUT) return ETIMEDOUT;
        name_close(coid); coid = -1;
        if (e != EBADF && e != ESRCH) return e;
    }
    return EHOSTDOWN;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    static dk_reply_t rep; static int len;
    int st;
    if ((st = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->offset == 0) {
        dk_msg_t m = { DK_MSG_STATUS, 0, "" };
        memset(&rep, 0, sizeof rep);
        if ((st = to_ctrl(&m, &rep, sizeof rep)) != 0) return st;
        len = (int)strnlen(rep.text, sizeof rep.text - 1);
        int add = snprintf(rep.text + len, sizeof rep.text - (size_t)len, "comm_pid=%d\ncomm_forwarded=%llu\ncomm_errors=%llu\n",
                           getpid(), fwd_ok, fwd_err);
        if (add > 0) len += add;
        if ((size_t)len >= sizeof rep.text) len = (int)sizeof rep.text - 1;
    }
    size_t left = ocb->offset < len ? (size_t)(len - ocb->offset) : 0;
    size_t nb = msg->i.nbytes < left ? msg->i.nbytes : left;
    MsgReply(ctp->rcvid, (long)nb, rep.text + ocb->offset, nb);
    ocb->offset += nb;
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int st;
    dk_msg_t m; memset(&m, 0, sizeof m);
    if ((st = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t nb = _IO_WRITE_GET_NBYTES(msg);
    if (nb > sizeof m.text) return E2BIG;              /* never forward a truncated command */
    int got = resmgr_msgget(ctp, m.text, nb, sizeof msg->i);
    if (got == -1) return errno;
    if ((size_t)got != nb) return EIO;
    m.type = DK_MSG_CMD; m.len = (uint16_t)nb;
    dk_reply_t rep; rep.err = 0;
    if ((st = to_ctrl(&m, &rep, sizeof rep.err)) != 0) { fwd_err++; return st; }
    fwd_ok++;
    if (rep.err) return rep.err;          /* controller's verdict goes back to the writer */
    _IO_SET_WRITE_NBYTES(ctp, nb);
    return _RESMGR_NPARTS(0);
}

int main(int argc, char **argv)
{
    int prio = 10;
    if (argc > 1) prio = atoi(argv[1]);
    dk_set_prio(prio);
    static resmgr_connect_funcs_t cf; static resmgr_io_funcs_t iof; static iofunc_attr_t attr;
    resmgr_attr_t ra; memset(&ra, 0, sizeof ra);
    ra.nparts_max = 1; ra.msg_max_size = 2048;
    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.read = io_read; iof.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    if (resmgr_attach(dpp, &ra, "/dev/dropkit", _FTYPE_ANY, 0, &cf, &iof, &attr) == -1) {
        perror("resmgr_attach /dev/dropkit"); return 1;
    }
    printf("dropkit-comm: pid %d owns /dev/dropkit, forwarding to %s (prio %d)\n", getpid(), DK_CTL_NAME, prio);
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) { perror("dispatch_context_alloc"); return 1; }
    for (;;) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (c == NULL) { if (errno == EINTR) continue; perror("dispatch_block"); return 1; }
        ctp = c;
        dispatch_handler(ctp);
    }
}
