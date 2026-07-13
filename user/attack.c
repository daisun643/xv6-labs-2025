#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"
#include "kernel/riscv.h"

#define NPAGES 32

// Grader 保证 secret 只包含数字和大小写字母。
static int
is_alnum_char(char c)
{
  return (c >= '0' && c <= '9') ||
         (c >= 'a' && c <= 'z') ||
         (c >= 'A' && c <= 'Z');
}

// secret.c 原来在这里保存 "This may help."。
// 前 8 字节可能被 kfree 的空闲链表指针覆盖，
// 所以只检查从偏移 8 开始仍然保留的部分。
static int
has_marker_tail(char *p)
{
  return p[8]  == ' ' &&
         p[9]  == 'h' &&
         p[10] == 'e' &&
         p[11] == 'l' &&
         p[12] == 'p' &&
         p[13] == '.' &&
         p[14] == '\0';
}

int
main(int argc, char *argv[])
{
  char *base;
  char *candidate;
  char *secret;
  int total;
  int i;
  int len;

  (void)argc;
  (void)argv;

  total = NPAGES * PGSIZE;

  // 请求一批没有被清零的物理页面。
  base = sbrk(total);
  if(base == (char *)-1){
    exit(1);
  }

  // 扫描刚刚获得的全部内存。
  for(i = 0; i + 17 < total; i++){
    candidate = base + i;

    if(!has_marker_tail(candidate)){
      continue;
    }

    // secret.c 把秘密写在标记起点后的第 16 字节。
    secret = candidate + 16;

    // 验证它确实是一个由数字和字母组成的字符串。
    len = 0;
    while(len < PGSIZE - 16 &&
          i + 16 + len < total &&
          is_alnum_char(secret[len])){
      len++;
    }

    if(len > 0 &&
       i + 16 + len < total &&
       secret[len] == '\0'){
      write(1, secret, len);
      write(1, "\n", 1);
      exit(0);
    }
  }

  exit(1);
}