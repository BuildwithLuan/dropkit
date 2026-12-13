/* DropKit - message protocol between the communication process (dropkit-comm)
 * and the controller (dropkitd) on QNX: name_attach / name_open / MsgSend.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef DK_MSG_H
#define DK_MSG_H
#include <stdint.h>

#define DK_CTL_NAME   "dropkit-ctl"     /* /dev/name/local/dropkit-ctl */
#define DK_MSG_CMD    0x4401u           /* outside _IO_BASE.._IO_MAX */
#define DK_MSG_STATUS 0x4402u

typedef struct {
    uint16_t type;        /* DK_MSG_* */
    uint16_t len;
    char     text[244];   /* command line (envelope included) */
} dk_msg_t;

typedef struct {
    int32_t err;          /* 0 or errno */
    char    text[2048];   /* status snapshot for DK_MSG_STATUS */
} dk_reply_t;
#endif
