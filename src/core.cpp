/*
 * 	    core.cpp                  (C) 2006-2008, Aurélien Croc (AP²C)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; version 2 of the License.
 * 
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the
 *  Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 *  $Id$
 * 
 */
#include "core.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <unistd.h>
#include "errlog.h"

#ifndef PIPE_BUF
#define PIPE_BUF 512
#endif

volatile sig_atomic_t jobCanceled = 0;
volatile sig_atomic_t outputBroken = 0;

bool writeOutput(const void *buf, size_t size, bool bestEffort)
{
    const unsigned char *p = (const unsigned char *)buf;

    while (size > 0) {
        if (!bestEffort && jobStopped())
            return false;

        struct pollfd pfd;
        pfd.fd = STDOUT_FILENO;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        int ret = poll(&pfd, 1, 100);
        if (ret == 0) {
            if (bestEffort)
                return false;
            continue;
        }
        if (ret < 0) {
            if (errno == EINTR) {
                if (bestEffort)
                    return false;
                continue;
            }
            outputBroken = 1;
            if (!bestEffort && !jobCanceled)
                ERRORMSG(_("Error while sending data to the printer (%u)"),
                    errno);
            return false;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            outputBroken = 1;
            if (!bestEffort && !jobCanceled)
                ERRORMSG(_("Error while sending data to the printer (%u)"),
                    (pfd.revents & POLLNVAL) ? EBADF : EPIPE);
            return false;
        }
        if (!(pfd.revents & POLLOUT))
            continue;

        size_t chunk = size > PIPE_BUF ? PIPE_BUF : size;
        ssize_t written = write(STDOUT_FILENO, p, chunk);
        if (written < 0) {
            if (errno == EINTR) {
                if (bestEffort)
                    return false;
                continue;
            }
            outputBroken = 1;
            if (!bestEffort && !jobCanceled)
                ERRORMSG(_("Error while sending data to the printer (%u)"),
                    errno);
            return false;
        }
        if (written == 0) {
            outputBroken = 1;
            if (!bestEffort && !jobCanceled)
                ERRORMSG(_("Error while sending data to the printer (%u)"),
                    errno);
            return false;
        }
        p += written;
        size -= written;
    }
    return true;
}

/* vim: set expandtab tabstop=4 shiftwidth=4 smarttab tw=80 cin enc=utf8: */

