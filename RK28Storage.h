/* RK2818 direct-storage compatibility. Licensed under Apache-2.0. */
#ifndef RK28_STORAGE_H
#define RK28_STORAGE_H
class Volume;
class VolumeManager;
namespace RK28Storage {
char *probeNandFilesystem(const char *devicePath);
void mountAliasIfReady(VolumeManager *vm);
int unmountAlias(Volume *volume, bool force);
}
#endif
