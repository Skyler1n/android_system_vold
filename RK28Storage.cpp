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

// libblkid checks MD RAID at the end of every unknown device before FAT.
// The stock RK28 NAND translation driver must not receive that tail probe.
// NAND is a directly formatted FAT volume: validate its BPB at sector zero.
namespace {
unsigned int fatLe16(const unsigned char *p) {
    return p[0] | (static_cast<unsigned int>(p[1]) << 8);
}
uint32_t fatLe32(const unsigned char *p) {
    return fatLe16(p) | (uint32_t(fatLe16(p + 2)) << 16);
}
bool validFatBootSector(const unsigned char *b) {
    if (b[510] != 0x55 || b[511] != 0xaa ||
            !((b[0] == 0xeb && b[2] == 0x90) || b[0] == 0xe9)) return false;
    const unsigned int bytes = fatLe16(b + 11);
    const unsigned int cluster = b[13];
    const unsigned int reserved = fatLe16(b + 14);
    const unsigned int fats = b[16];
    if ((bytes != 512 && bytes != 1024 && bytes != 2048 && bytes != 4096) ||
            !cluster || cluster > 128 || (cluster & (cluster - 1)) ||
            !reserved || (fats != 1 && fats != 2)) return false;
    const unsigned int roots = fatLe16(b + 17);
    const uint32_t total = fatLe16(b + 19) ? fatLe16(b + 19) : fatLe32(b + 32);
    const unsigned int fat16 = fatLe16(b + 22);
    const uint32_t fatSize = fat16 ? fat16 : fatLe32(b + 36);
    const uint64_t overhead = uint64_t(reserved) + uint64_t(fats) * fatSize
            + (uint64_t(roots) * 32 + bytes - 1) / bytes;
    if (!fatSize || total <= overhead) return false;
    const uint64_t clusters = (total - overhead) / cluster;
    if (!clusters || clusters >= 0x0ffffff5) return false;
    if (clusters < 65525) {
        const unsigned int bits = clusters < 4085 ? 12 : 16;
        return fat16 && roots && ((roots * 32) % bytes == 0)
                && uint64_t(fatSize) * bytes * 8 >= (clusters + 2) * bits;
    }
    return !fat16 && !roots && fatLe16(b + 42) == 0
            && fatLe32(b + 44) >= 2 && fatLe32(b + 44) < clusters + 2
            && uint64_t(fatSize) * bytes / 4 >= clusters + 2;
}
}

char *RK28Storage::probeNandFilesystem(const char *devicePath) {
    unsigned char sector[512];
    int fd = open(devicePath, O_RDONLY);
    if (fd < 0) {
        SLOGE("Cannot open NAND boot sector %s: %s", devicePath, strerror(errno));
        return NULL;
    }
    ssize_t bytes;
    do { bytes = read(fd, sector, sizeof(sector)); } while (bytes < 0 && errno == EINTR);
    close(fd);
    if (bytes == sizeof(sector) && validFatBootSector(sector)) {
        SLOGI("NAND FAT boot sector verified on %s; skipping RAID tail probe", devicePath);
        return strdup("vfat");
    }
    SLOGE("NAND FAT boot sector invalid on %s; not running unsafe tail probes", devicePath);
    return NULL;
}
