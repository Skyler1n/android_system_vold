/* RK2818 direct-storage compatibility. Licensed under Apache-2.0. */
#define LOG_TAG "RK28Storage"
#include <cutils/log.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include "RK28Storage.h"
#include "VolumeManager.h"
#include "Process.h"

namespace {
const char *const kNand = "/mnt/nand";
const char *const kSd = "/mnt/sdcard";
const char *const kAlias = "/mnt/nand/external_sd";
pthread_mutex_t aliasLock = PTHREAD_MUTEX_INITIALIZER;

bool isMounted(const char *path) {
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) return false;
    char line[4096], target[4096];
    bool found = false;
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "%*s %4095s", target) == 1 && !strcmp(target, path)) {
            found = true;
            break;
        }
    }
    fclose(fp);
    return found;
}

bool emptyDirectory(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return false;
    bool empty = true;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
            empty = false;
            break;
        }
    }
    closedir(dir);
    return empty;
}
}

void RK28Storage::mountAliasIfReady(VolumeManager *vm) {
    pthread_mutex_lock(&aliasLock);
    Volume *nand = vm->lookupVolume("nand");
    Volume *sd = vm->lookupVolume("sdcard");
    if (nand && sd && nand->getState() == Volume::State_Mounted &&
            sd->getState() == Volume::State_Mounted &&
            isMounted(kNand) && isMounted(kSd) && !isMounted(kAlias)) {
        struct stat st;
        if (mkdir(kAlias, 0775) && errno != EEXIST) {
            SLOGE("Cannot create %s: %s", kAlias, strerror(errno));
        } else if (lstat(kAlias, &st) || !S_ISDIR(st.st_mode) ||
                !emptyDirectory(kAlias)) {
            // Never obscure user files or follow a symlink as a mount target.
            SLOGE("Refusing to obscure non-empty/non-directory %s", kAlias);
        } else if (mount(kSd, kAlias, NULL, MS_BIND, NULL)) {
            SLOGE("Cannot bind %s to %s: %s", kSd, kAlias, strerror(errno));
        } else {
            SLOGI("TF card available at %s (also %s)", kAlias, kSd);
        }
    }
    pthread_mutex_unlock(&aliasLock);
}

int RK28Storage::unmountAlias(Volume *volume, bool force) {
    if (strcmp(volume->getMountpoint(), kNand) &&
            strcmp(volume->getMountpoint(), kSd)) return 0;
    pthread_mutex_lock(&aliasLock);
    int result = 0;
    if (isMounted(kAlias)) {
        result = -1;
        for (int tries = 5; tries >= 0; --tries) {
            if (!umount(kAlias) || errno == EINVAL || errno == ENOENT) {
                SLOGI("Detached %s before unmount/share", kAlias);
                result = 0;
                break;
            }
            if (errno != EBUSY) break;
            int action = force ? (tries == 0 ? 2 : tries == 1 ? 1 : 0) : 0;
            Process::killProcessesWithOpenFiles(kAlias, action);
            usleep(200000);
        }
        if (result) {
            errno = EBUSY;
            SLOGE("Cannot detach busy %s; keeping volumes mounted", kAlias);
        }
    }
    pthread_mutex_unlock(&aliasLock);
    return result;
}

