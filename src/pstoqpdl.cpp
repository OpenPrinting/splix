/*
 * 	    pstoqpdl.cpp              (C) 2007-2008, Aurélien Croc (AP²C)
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
#include "ppdfile.h"
#include "errlog.h"
#include "version.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/types.h>


/*
 * Appel des filtres
 * Filter call
 */
static char *_toLower(const char *data)
{
    if (!data)
        return NULL;

    char *tmp = new char[strlen(data) + 1];
    size_t i;

    for (i=0; data[i]; i++)
        tmp[i] = (char) tolower((unsigned char)data[i]);
    tmp[i] = 0;
    return tmp;
}

static int _waitForChild(pid_t pid, const char *name)
{
    int status = 0;

    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR) {
            ERRORMSG(_("Cannot wait for %s (%i)"), name, errno);
            return 1;
        }
    }
    if (!WIFEXITED(status))
        return 1;
    return WEXITSTATUS(status);
}

static bool _linkFilters(const char *arg1, const char *arg2, const char *arg3,
    const char *arg4, const char *arg5, pid_t *splixPid, pid_t *rasterPid) 
{
    int rasterInput[2], rasterOutput[2];
    pid_t raster, splix;

    // Call pstoraster
    if (pipe(rasterInput)) {
        ERRORMSG(_("Cannot create pipe (%i)"), errno);
        return false;
    }
    if (pipe(rasterOutput)) {
        ERRORMSG(_("Cannot create pipe (%i)"), errno);
        close(rasterInput[0]);
        close(rasterInput[1]);
        return false;
    }

    // Launch SpliX
    splix = fork();
    if (splix < 0) {
        ERRORMSG(_("Cannot fork rastertoqpdl (%i)"), errno);
        close(rasterInput[0]);
        close(rasterInput[1]);
        close(rasterOutput[0]);
        close(rasterOutput[1]);
        return false;
    }
    if (!splix) {
        // SpliX code
        close(rasterInput[1]);
        close(rasterInput[0]);
        close(rasterOutput[1]);
        if (rasterOutput[0] != STDIN_FILENO) {
            if (dup2(rasterOutput[0], STDIN_FILENO) == -1) {
                ERRORMSG(_("Cannot duplicate pipe fd (%i)"), errno);
                _exit(1);
            }
            close(rasterOutput[0]);
        }
        execl(RASTERDIR "/" RASTERTOQPDL, RASTERDIR "/" RASTERTOQPDL, arg1, 
            arg2, arg3, arg4, arg5, (char *)NULL);
        ERRORMSG(_("Cannot execute rastertoqpdl (%i)"), errno);
        _exit(1);
    }
    DEBUGMSG(_("SpliX launched with PID=%ld"), (long)splix);
    
    // Launch the raster
    close(rasterOutput[0]);
    raster = fork();
    if (raster < 0) {
        ERRORMSG(_("Cannot fork raster filter (%i)"), errno);
        close(rasterInput[0]);
        close(rasterInput[1]);
        close(rasterOutput[1]);
        _waitForChild(splix, "rastertoqpdl");
        return false;
    }
    if (!raster) {
        // Raster code
        close(rasterInput[1]);
        if (rasterInput[0] != STDIN_FILENO) {
            if (dup2(rasterInput[0], STDIN_FILENO) == -1) {
                ERRORMSG(_("Cannot duplicate pipe fd (%i)"), errno);
                _exit(1);
            }
            close(rasterInput[0]);
        }
        if (rasterOutput[1] != STDOUT_FILENO) {
            if (dup2(rasterOutput[1], STDOUT_FILENO) == -1) {
                ERRORMSG(_("Cannot duplicate pipe fd (%i)"), errno);
                _exit(1);
            }
            close(rasterOutput[1]);
        }
        if (access(RASTERDIR "/" GSTORASTER, F_OK) != -1) {
            // gstoraster filter exists
            execl(RASTERDIR "/" GSTORASTER, RASTERDIR "/" GSTORASTER, arg1, arg2, 
                arg3, arg4, arg5,(char *)NULL);
            ERRORMSG(_("Cannot execute gstoraster (%i)"), errno);
        } else {
            // use pstoraster if gstoraster doesn't exist
            execl(RASTERDIR "/" PSTORASTER, RASTERDIR "/" PSTORASTER, arg1, arg2, 
                arg3, arg4, arg5,(char *)NULL);
            ERRORMSG(_("Cannot execute %s (%i)"), PSTORASTER, errno);
        }
        _exit(1);
    }
    DEBUGMSG(_("raster launched with PID=%ld"), (long)raster);
    if (rasterInput[1] != STDOUT_FILENO) {
        if (dup2(rasterInput[1], STDOUT_FILENO) == -1) {
            ERRORMSG(_("Cannot redirect stdout to pipe (%i)"), errno);
            close(rasterInput[0]);
            close(rasterInput[1]);
            close(rasterOutput[1]);
            _waitForChild(raster, "raster filter");
            _waitForChild(splix, "rastertoqpdl");
            return false;
        }
        close(rasterInput[1]);
    }
    close(rasterInput[0]);
    close(rasterOutput[1]);

    *splixPid = splix;
    *rasterPid = raster;
    return true;
}



/*
 * Lecture des fichiers CRD / CSA
 * CSA / CRD read
 */
static char *_readCMSFile(PPDFile& ppd, const char *manufacturer, bool csa)
{
    unsigned long xResolution=0, yResolution=0;
    size_t size;
    PPDValue resolution;
    const char *file;
    char *tmp, *res;
    struct stat fi;
    FILE *handle;

    // Get the base filename
    if (!manufacturer || !(*manufacturer))
        return NULL;
    file = ppd.get("CMSFile", "General");
    if (!file || !(*file))
        return NULL;

    // Get the resolution
    resolution = ppd.get("Resolution");
    if (resolution == "1200dpi")
        xResolution = yResolution = 1200;
    else if (resolution == "600dpi")
        xResolution = yResolution = 600;
    else if (resolution == "1200x600dpi") {
        xResolution = 1200;
        yResolution = 600;
    } else if (resolution == "300dpi") 
        xResolution = yResolution = 300;

    // Get the real filename
    size = strlen(CUPSPROFILE) + strlen(manufacturer) + strlen(file) + 64;
    tmp = new char[size];
    if (xResolution)
        snprintf(tmp, size, CUPSPROFILE "/%s/%s-%lux%lucms%s", manufacturer,
            file, xResolution, yResolution, csa ? "2" : "");
    if (!xResolution || access(tmp, R_OK))
        snprintf(tmp, size, CUPSPROFILE "/%s/%scms%s", manufacturer,
            file, csa ? "2" : "");

    // Check if it exists, open it and read it
    handle = fopen(tmp, "r");
    if (!handle || fstat(fileno(handle), &fi)) {
        ERRORMSG(_("Cannot open CMS file %s (%i)"), tmp, errno);
        if (handle)
            fclose(handle);
        delete[] tmp;
        return NULL;
    }
    if (!S_ISREG(fi.st_mode) || fi.st_size <= 0) {
        ERRORMSG(_("CMS file %s is empty or not a regular file"), tmp);
        delete[] tmp;
        fclose(handle);
        return NULL;
    }
    size = (size_t)fi.st_size;
    if ((off_t)size != fi.st_size || size == (size_t)-1) {
        ERRORMSG(_("CMS file %s is too large"), tmp);
        delete[] tmp;
        fclose(handle);
        return NULL;
    }
    res = new char[size + 1];
    if (fread(res, 1, size, handle) != size) {
        ERRORMSG(_("Cannot read CMS file %s (%i)"), tmp, errno);
        delete[] tmp;
        delete[] res;
        fclose(handle);
        return NULL;
    }
    res[size] = 0;
    fclose(handle);
    delete[] tmp;

    return res;
}



/*
 * PROGRAMME PRINCIPAL
 * MAIN ROUTINE
 */
int main(int argc, char **argv)
{
    const char *jobid, *user, *title, *options, *ppdFile, *file;
    const char *paperType, *manufacturer;
    unsigned long copies;
    bool pageSetup=false, ioError=false;
    char buffer[1024];
    char *crd, *csa;
    pid_t splixPid, rasterPid;
    int splixStatus, rasterStatus;
    PPDFile ppd;

    // Check the given arguments
    if (argc != 6 && argc != 7) {
        fprintf(stderr, _("Usage: %s job-id user title copies options "
            "[file]\n"), argv[0]);
        return 1;
    }
    jobid = argv[1];
    user = argv[2];
    title = argv[3];
    options = argv[5];
    file = argc == 7 ? argv[6] : NULL;
    copies = strtol(argv[4], (char **)NULL, 10);
    ppdFile = getenv("PPD");

    // Get more information on the SpliX environment (for debugging)
    DEBUGMSG(_("PS => SpliX filter V. %s by Aurélien Croc (AP²C)"), VERSION);
    DEBUGMSG(_("More information at: http://splix.ap2c.org"));

    // Open the given file
    if (file && !freopen(file, "r", stdin)) {
        ERRORMSG(_("Cannot open file %s"), file);
        return errno;
    }

    // Open the PPD file and get paper information
    if (!ppd.open(ppdFile, PPDVERSION, options))
        return 1;
    manufacturer = _toLower(ppd.get("Manufacturer"));
    paperType = ppd.get("MediaType");
    if (paperType && !(strcasecmp(paperType, "OFF")))
        paperType = "NORMAL";

    // Call the other filters
    if (!_linkFilters(argv[1], argv[2], argv[3], argv[4], argv[5], &splixPid,
            &rasterPid)) {
        ERRORMSG(_("Filter error.. Cannot continue"));
        delete[] manufacturer;
        return 1;
    }

    // Get the CRD and CSA information and send the PostScript data
    crd = _readCMSFile(ppd, manufacturer, false);
    csa = _readCMSFile(ppd, manufacturer, true);
    if (!crd || !csa) {
        WARNMSG(_("CMS data are missing. Color correction aborted"));
        if (crd) {
            delete[] crd;
            crd = NULL;
        }
        if (csa) {
            delete[] csa;
            csa = NULL;
        }
        size_t nread;
        while ((nread = fread(buffer, 1, sizeof(buffer), stdin)) > 0) {
            if (fwrite(buffer, 1, nread, stdout) != nread)
                break;
        }
    } else {

        // Insert the MediaChoice and colour correction information into
        // the postscript header.
        //
        // Look for a "%%Creator" line in the postscript header, and
        // insert the information before it.
        //
        // Postscript that is created by pdftops from content from Apple 
        // iOS devices (iPad etc) seems not to have a "%%Creator" line in
        // the header, so we insert a dummy one. Without this, pstoqpdl
        // seems to crash ghostscript.
        //
        // NB: according to the PostScript Document Structuring Conventions
        // (DSC) specification the end of the postscript header should be
        // the "%%EndComments" line - see:
        // http://partners.adobe.com/public/developer/en/ps/5001.DSC_Spec.pdf


        // search each line in the postscript header
        while (fgets(buffer, sizeof(buffer), stdin)) {

            if (!strncmp(buffer, "%%Creator", 9) ||
                !strncmp(buffer, "%%LanguageLevel:", 16)) {
                // found a "%%Creator" line

                // emit the MediaChoice and colour correction information
                if (paperType)
                    fprintf(stdout, "/MediaChoice (%s) def\n", paperType);
                fprintf(stdout, "%s", crd);
                fprintf(stdout, "%s", csa);

                // emit the original "%%Creator" line
                fprintf(stdout, "%s", (char *)&buffer); 

                // stop scanning the header
                break;
            }


            if (!strncmp(buffer, "%%EndComments", 13)) {
                // reached end of header without finding a "%%Creator" line

                // emit the MediaChoice and colour correction information
                if (paperType)
                    fprintf(stdout, "/MediaChoice (%s) def\n", paperType);
                fprintf(stdout, "%s", crd);
                fprintf(stdout, "%s", csa);

                // emit a dummy "%%Creator" line
                DEBUGMSG(_("inserting dummy \"Creator\" entry in postscript header"));
                fprintf(stdout, "%s\n", "%%Creator: SpliX pstoqpdl filter");

                // emit the original "%%EndComments" line
                fprintf(stdout, "%s", (char *)&buffer);

                // stop scanning the header
                break;
            }


            if (!strncmp(buffer, "%%BeginPro", 10) ||
                !strncmp(buffer, "%%BeginRes", 10)) {
                // we shouldn't find either of these lines in the header

                ERRORMSG(_("End of PostScript header not found"));

                // emit the line that was found
                fprintf(stdout, "%s", (char *)&buffer); 

                // stop scanning the header
                break;
            }

            // encountered some other kind of header line - just emit it
            fprintf(stdout, "%s", (char *)&buffer); 
        }


        // Check for each page
        while (fgets(buffer, sizeof(buffer), stdin)) {
            if (!strncmp(buffer, "%%Page:", 7)) {
                char tmp[sizeof(buffer)];

                if (!fgets(tmp, sizeof(tmp), stdin)) {
                    fprintf(stdout, "%s", (char *)&buffer);
                    break;
                }
                if (!strncmp(tmp, "%%BeginPageSetup", 16))
                    pageSetup = true;
                else
                    fprintf(stdout, "%s", csa);
                fprintf(stdout, "%s", (char *)&buffer);
                fprintf(stdout, "%s", (char *)&tmp);
            } else if (pageSetup && !strncmp(buffer, "%%EndPageSetup", 14)) {
                fprintf(stdout, "%s", (char *)&buffer);
                fprintf(stdout, "%s", csa);
                pageSetup = false;
            } else 
                fprintf(stdout, "%s", (char *)&buffer);
        }
    }


    // Check stream I/O errors, close output, and wait for child filters
    if (ferror(stdin)) {
        ERRORMSG(_("Error while reading PostScript input"));
        ioError = true;
    }
    if (ferror(stdout)) {
        ERRORMSG(_("Error while writing PostScript data"));
        ioError = true;
    }
    if (fclose(stdout) != 0) {
        ERRORMSG(_("Error while closing filter output (%i)"), errno);
        ioError = true;
    }
    rasterStatus = _waitForChild(rasterPid, "raster filter");
    splixStatus = _waitForChild(splixPid, "rastertoqpdl");

    if (crd)
        delete[] crd;
    if (csa)
        delete[] csa;
    if (manufacturer)
        delete[] manufacturer;
    if (splixStatus != 0)
        return splixStatus;
    if (rasterStatus != 0)
        return rasterStatus;
    if (ioError)
        return 1;
    return 0;
}

/* vim: set expandtab tabstop=4 shiftwidth=4 smarttab tw=80 cin enc=utf8: */

