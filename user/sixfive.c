#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#define true 1
#define false 0

int isb(const char c){
    static const char* b=" -\r\t\n./,\0";
    static const int sz=sizeof(b);
    for(int i = 0; i < sz; i++){
        if(c == b[i]){
            return true;
        }
    }
    return false;
}

void output(const char num[128], const int sz){
    if(sz==0) return ;
    int is_all_num=true;
    for(int i=0;i<sz;i++){
        if(num[i]<'0' || num[i]>'9'){
            is_all_num=false;
            break;
        }
    }
    if(!is_all_num) return;
    int x=atoi(num);
    if(x%6==0 || x%5==0) printf("%d\n", x);
}

int
main(int argc, char *argv[])
{
    for(int i=1;i<argc;i++){
        int fd;
        char buf[128];
        int n;
        if ((fd = open(argv[i], O_RDONLY)) < 0) {
            printf("Failed to open file\n");
            exit(1);
        }

        char num[128];
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            int sz=sizeof(buf);
            int cur=0;
            for(int i=0;i<sz;i++){
                if(buf[i]==0) break;
                if(isb(buf[i])){
                    num[cur]='\0';
                    output(num, cur);
                    cur=0;
                }
                else{
                    num[cur++]=buf[i];
                }
            }
            output(num, cur);
        }

        close(fd);
    }
    exit(0);
}
