/* dropkit-ctl - send one command to dropkitd with a sequence number and a
 * timestamp ("@<seq> <client_ms> <command>"), and report whether the
 * controller accepted it.
 *   dropkit-ctl start 10            seq = monotonic microseconds (always increasing)
 *   dropkit-ctl -s 1 stop           force a sequence number (replay / out-of-order test)
 *   dropkit-ctl -a 5000 start 10    backdate the timestamp by 5 s (stale command test)
 *   dropkit-ctl -P start 10         plain command without the envelope
 *   dropkit-ctl status              print the status snapshot
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. */
#include "dk_plat.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
#ifdef __QNXNTO__
    const char *dev = "/dev/dropkit";
#else
    const char *dev = "/tmp/dropkit.ctl";
#endif
    unsigned long long seq = 0; long age = 0; int plain = 0, o;
    while ((o = getopt(argc, argv, "d:s:a:Ph")) != -1) switch (o) {
        case 'd': dev = optarg; break;
        case 's': seq = strtoull(optarg, NULL, 10); break;
        case 'a': age = atol(optarg); break;
        case 'P': plain = 1; break;
        default:
            fprintf(stderr, "usage: %s [-d dev] [-s seq] [-a backdate_ms] [-P] command...|status\n", argv[0]);
            return o == 'h' ? 0 : 2;
    }
    if (optind >= argc) { fprintf(stderr, "no command\n"); return 2; }
    char cmd[200] = "";
    for (int i = optind; i < argc; i++) {
        if (i > optind) strncat(cmd, " ", sizeof cmd - strlen(cmd) - 1);
        strncat(cmd, argv[i], sizeof cmd - strlen(cmd) - 1);
    }
#ifdef __QNXNTO__
    if (!strcmp(cmd, "status")) {
        int fd = open(dev, O_RDONLY);
        if (fd < 0) { fprintf(stderr, "%s: %s\n", dev, strerror(errno)); return 1; }
        char b[2048]; ssize_t n;
        while ((n = read(fd, b, sizeof b)) > 0) fwrite(b, 1, (size_t)n, stdout);
        close(fd);
        return 0;
    }
#else
    if (!strcmp(cmd, "status")) plain = 1;      /* host FIFO: dropkitd prints the snapshot on its stdout */
#endif
    uint64_t now_ns = dk_now_ns();
    if (!seq) seq = now_ns / 1000ull;
    char line[256];
    if (plain) snprintf(line, sizeof line, "%s\n", cmd);
    else snprintf(line, sizeof line, "@%llu %llu %s\n", seq, (unsigned long long)(now_ns / 1000000ull - (uint64_t)age), cmd);
    int fd = open(dev, O_WRONLY);
    if (fd < 0) { fprintf(stderr, "%s: %s\n", dev, strerror(errno)); return 1; }
    ssize_t w = write(fd, line, strlen(line));
    int e = errno;
    close(fd);
    line[strlen(line) - 1] = 0;
    if (w < 0) { printf("'%s' -> REJECTED: %s\n", line, strerror(e)); return 1; }
#ifdef __QNXNTO__
    printf("'%s' -> accepted\n", line);
#else
    printf("'%s' -> sent (host FIFO: the verdict is in dropkitd's output)\n", line);
#endif
    return 0;
}
