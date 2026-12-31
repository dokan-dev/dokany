#include <dokan/dokan.h>
#include <stdio.h>
#ifdef DOKAN_TEST_FUSE
#include <fuse/fuse.h>
#endif

int main(void) {
  ULONG version = DokanVersion();
  printf("DokanVersion=%lu.%lu.%lu (0x%08lx)\n",
         (unsigned long)DOKAN_VERSION_MAJOR(version),
         (unsigned long)DOKAN_VERSION_MINOR(version),
         (unsigned long)DOKAN_VERSION_PATCH(version), (unsigned long)version);
  if (version != DOKAN_VERSION || DOKAN_VERSION_MAJOR(version) != 3u) {
    fprintf(stderr,
            "Expected DokanVersion() == 0x%08lx (major 3), got 0x%08lx\n",
            (unsigned long)DOKAN_VERSION, (unsigned long)version);
    return 1;
  }
  ULONG64 active_features = 0xFFFFFFFFFFFFFFFFULL;
  SetLastError(ERROR_SUCCESS);
  if (DokanGetActiveFeatures(NULL, &active_features) != FALSE ||
      GetLastError() != ERROR_INVALID_HANDLE || active_features != 0ULL) {
    fprintf(stderr,
            "DokanGetActiveFeatures(NULL) unexpected result: features=0x%llx "
            "error=%lu\n",
            (unsigned long long)active_features, (unsigned long)GetLastError());
    return 1;
  }
  int init_status = DokanInit(NULL);
  if (init_status != DOKAN_SUCCESS) {
    fprintf(stderr, "DokanInit(NULL) failed: status=%d error=%lu\n",
            init_status, (unsigned long)GetLastError());
    return 1;
  }
  int shutdown_status = DokanShutdown();
  if (shutdown_status != DOKAN_SUCCESS) {
    fprintf(stderr, "DokanShutdown() failed: status=%d error=%lu\n",
            shutdown_status, (unsigned long)GetLastError());
    return 1;
  }
#ifdef DOKAN_TEST_FUSE
  int fuse_ver = fuse_version();
  printf("FuseVersion=%d\n", fuse_ver);
  if (fuse_ver != FUSE_VERSION) {
    fprintf(stderr, "Expected fuse_version() == %d, got %d\n", FUSE_VERSION,
            fuse_ver);
    return 1;
  }
#endif
  return 0;
}
