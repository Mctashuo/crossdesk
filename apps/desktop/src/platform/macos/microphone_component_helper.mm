#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
  // mv(1) cannot replace a populated bundle directory in one rename.
  if (argc == 4 && (!strcmp(argv[1], "publish") || !strcmp(argv[1], "exchange"))) {
    if (renamex_np(argv[2], argv[3], !strcmp(argv[1], "exchange") ? RENAME_SWAP : RENAME_EXCL) == 0)
      return 0;
    perror("renamex_np");
  }
  return 1;
}
