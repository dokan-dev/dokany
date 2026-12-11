#include <dokan/dokan.h>
#include <stdio.h>
#ifdef DOKAN_TEST_FUSE
#include <fuse/fuse.h>
#endif

int main(void) {
  ULONG version = DokanVersion();
  printf("DokanVersion=%lu\n", (unsigned long)version);
  if (version < 300) {
    fprintf(stderr, "Expected DokanVersion() >= 300, got %lu\n",
            (unsigned long)version);
    return 1;
  }
#ifdef DOKAN_TEST_FUSE
  int fuse_ver = fuse_version();
  printf("FuseVersion=%d\n", fuse_ver);
  if (fuse_ver <= 0) {
    fprintf(stderr, "Expected fuse_version() > 0, got %d\n", fuse_ver);
    return 1;
  }
#endif
  return 0;
}
