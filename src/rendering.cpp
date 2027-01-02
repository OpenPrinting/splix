/*
 * 	    rendering.cpp             (C) 2006-2008, Aurélien Croc (AP²C)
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
#include "rendering.h"
#include "core.h"
#include "qpdl.h"
#include "page.h"
#include "cache.h"
#include "errlog.h"
#include "colors.h"
#include "request.h"
#include "printer.h"
#include "compress.h"
#include "document.h"

#ifndef DISABLE_THREADS
#include <pthread.h>
#include <signal.h>
#include "semaphore.h"

static Document document;
static Semaphore _lock;
static bool _returnState=true;

/*
 * This function is executed by each compression thread
 * It compress each page, page by page and store them
 * into the cache
 */
static void *_compressPage(void* data)
{
    const Request *request = (const Request *)data;
    bool rotateEvenPages;
    Page* page;

    rotateEvenPages = request->duplex() == Request::ManualLongEdge;
    do {
        // Load the page
        {
            _lock.lock();
            page = document.getNextRawPage(*request);
            _lock.unlock();
        }
        if (!page) {
            if (!jobStopped())
                setNumberOfPages(document.numberOfPages());
            break;
        }

        // Make rotation on even pages for ManualLongEdge duplex mode
        if (rotateEvenPages && !(page->pageNr() % 2)) {
            page->rotate();
        }

        // Apply some colors optimizations
#ifndef DISABLE_BLACKOPTIM
        applyBlackOptimization(page);
#endif /* DISABLE_BLACKOPTIM */

        // Compress the page
        if (jobStopped()) {
            delete page;
            break;
        }
        if (compressPage(*request, page)) {
            DEBUGMSG(_("Page %lu has been compressed and is ready for "
                "rendering"), page->pageNr());
        } else {
            ERRORMSG(_("Error while compressing the page. Check the previous "
                "message. Trying to print the other pages."));
            page->setEmpty();
            _returnState = false;
        }
        if (jobStopped()) {
            delete page;
            break;
        }
        registerPage(page);
    } while (page);

    if (jobStopped())
        cancelCache();

    DEBUGMSG(_("Compression thread: work done. See ya"));

    return NULL;
}

bool render(Request& request)
{
    bool manualDuplex=false, checkLastPage=false, lastPage=false;
    bool pjlHeaderSent=false, renderInterrupted=false;
    pthread_t threads[THREADS];
    sigset_t termSet, oldSet;
    Page *page;

    if (jobCanceled)
        return true;

    // Load the document
    if (!document.load(request)) {
        if (jobCanceled)
            return true;
        ERRORMSG(_("Error while rendering the request. Check the previous "
            "message"));
        return false;
    }

    // Block SIGTERM in compression threads so signals are delivered to the
    // main thread
    sigemptyset(&termSet);
    sigaddset(&termSet, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &termSet, &oldSet);

    // Load the compression threads
    for (unsigned int i=0; i < THREADS; i++) {
        if (pthread_create(&threads[i], NULL, _compressPage, (void*)&request)) {
            pthread_sigmask(SIG_SETMASK, &oldSet, NULL);
            ERRORMSG(_("Cannot load compression threads. Operation aborted."));
            return false;
        }
    }
    pthread_sigmask(SIG_SETMASK, &oldSet, NULL);

    // Prepare the manual duplex
    if (request.duplex() == Request::ManualLongEdge || 
        request.duplex() == Request::ManualShortEdge) {
            manualDuplex = true;
            setCachePolicy(EvenDecreasing);
    }

    //Load the first page
    /*
     * NOTE: To prevent printer timeout, PJL header must be sent when the first
     * page to render is available (which is very quickly for normal request but
     * can take very long time if a big document in manual duplex is printed).
     */
    page = getNextPage();

    if (!jobStopped()) {
        // Prevent troubles if the last page is an odd page (in manual duplex mode)
        if (manualDuplex && document.numberOfPages() % 2)
            checkLastPage = true;

        // Send the PJL Header
        bool headerOk;
        if (page)
            headerOk = request.printer()->sendPJLHeader(request,
                page->compression(), page->xResolution(), page->yResolution());
        else
            headerOk = request.printer()->sendPJLHeader(request, 0, 0, 0);
        if (headerOk) {
            pjlHeaderSent = true;
        } else {
            if (!jobCanceled)
                _returnState = false;
            if (outputBroken)
                cancelCache();
        }
    }

    // Render the whole document
    while (page && pjlHeaderSent && !jobStopped()) {
        if (checkLastPage && document.numberOfPages() == page->pageNr())
            lastPage = true;
        if (!page->isEmpty()) {
            if (!renderPage(request, page, lastPage)) {
                if (jobCanceled) {
                    renderInterrupted = true;
                    break;
                }
                if (outputBroken) {
                    renderInterrupted = true;
                    _returnState = false;
                    cancelCache();
                    break;
                }
                ERRORMSG(_("Error while rendering the page. Check the previous "
                    "message. Trying to print the other pages."));
                _returnState = false;
            }
            fprintf(stderr, "PAGE: %lu %lu\n", page->pageNr(), page->copiesNr());
        }
        delete page;
        page = getNextPage();
    }
    delete page;

    // Send the PJL footer
    if (pjlHeaderSent && !renderInterrupted && !outputBroken) {
        if (!request.printer()->sendPJLFooter(request) && !jobCanceled)
            _returnState = false;
    }

    // Wait for threads to be finished
    for (unsigned int i=0; i < THREADS; i++) {
        void *result;

        if (pthread_join(threads[i], &result))
            ERRORMSG(_("An error occurred while waiting the end of a thread"));
    }

    if (jobCanceled) {
        DEBUGMSG(_("Job canceled"));
        return true;
    }

    return _returnState;
}


#else /* DISABLE_THREADS */

bool render(Request& request)
{
    bool pjlHeaderSent = false, renderInterrupted = false, ok = true;
    Document document;
    Page* page;

    if (jobCanceled)
        return true;

    // Load the document
    if (!document.load(request)) {
        if (jobCanceled)
            return true;
        ERRORMSG(_("Error while rendering the request. Check the previous "
            "message"));
        return false;
    }

    // Get first Page
    page = document.getNextRawPage(request);

    if (!jobStopped()) {
        // Send the PJL Header
        bool headerOk;
        if (page)
            headerOk = request.printer()->sendPJLHeader(request,
                page->compression(), page->xResolution(), page->yResolution());
        else
            headerOk = request.printer()->sendPJLHeader(request, 0, 0, 0);
        if (headerOk)
            pjlHeaderSent = true;
        else if (!jobCanceled)
            ok = false;
    }

    // Send each page
    while (page && pjlHeaderSent && !jobStopped()) {
#ifndef DISABLE_BLACKOPTIM
        applyBlackOptimization(page);
#endif /* DISABLE_BLACKOPTIM */
        if (compressPage(request, page)) {
            if (jobCanceled)
                break;
            if (!renderPage(request, page)) {
                if (jobCanceled) {
                    renderInterrupted = true;
                    break;
                }
                if (outputBroken) {
                    renderInterrupted = true;
                    ok = false;
                    break;
                }
                ERRORMSG(_("Error while rendering the page. Check the previous "
                            "message. Trying to print the other pages."));
            }
        } else
            ERRORMSG(_("Error while compressing the page. Check the previous "
                "message. Trying to print the other pages."));
        fprintf(stderr, "PAGE: %lu %lu\n", page->pageNr(), page->copiesNr());
        delete page;
        page = document.getNextRawPage(request);
    }
    delete page;

    // Send the PJL footer
    if (pjlHeaderSent && !renderInterrupted && !outputBroken) {
        if (!request.printer()->sendPJLFooter(request) && !jobCanceled)
            ok = false;
    }

    if (jobCanceled) {
        DEBUGMSG(_("Job canceled"));
        return true;
    }

    return ok;
}

#endif /* DISABLE_THREADS */

/* vim: set expandtab tabstop=4 shiftwidth=4 smarttab tw=80 cin enc=utf8: */

