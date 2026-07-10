#include "kernel/types.h"
#include "kernel/stat.h"
// #include "user/printf.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  if(argc == 1){
    printf("No args!\n");
    exit(-1);
  }
  int sleep_time = atoi(argv[1]);
  pause(sleep_time);
  exit(0);
}
