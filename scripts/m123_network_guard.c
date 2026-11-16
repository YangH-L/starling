#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int secret(const char* path) {
    if(!path || !strstr(path,".starling.env")) return 0;
    char resolved[4096];
    return realpath(path,resolved) && strcmp(resolved,"/home/vm/.starling.env")==0;
}
int open(const char* path,int flags,...) {
    static int (*fn)(const char*,int,...);
    if(!fn) fn=dlsym(RTLD_NEXT,"open");
    if(secret(path)) {errno=EACCES;return -1;}
    if(flags&O_CREAT) {va_list v;va_start(v,flags);int m=va_arg(v,int);va_end(v);return fn(path,flags,m);}
    return fn(path,flags);
}
int open64(const char* path,int flags,...) {
    static int (*fn)(const char*,int,...);
    if(!fn) fn=dlsym(RTLD_NEXT,"open64");
    if(secret(path)) {errno=EACCES;return -1;}
    if(flags&O_CREAT) {va_list v;va_start(v,flags);int m=va_arg(v,int);va_end(v);return fn(path,flags,m);}
    return fn(path,flags);
}
FILE* fopen(const char* path,const char* mode) {
    static FILE* (*fn)(const char*,const char*);
    if(!fn) fn=dlsym(RTLD_NEXT,"fopen");
    if(secret(path)) {errno=EACCES;return NULL;}
    return fn(path,mode);
}
FILE* fopen64(const char* path,const char* mode) {
    static FILE* (*fn)(const char*,const char*);
    if(!fn) fn=dlsym(RTLD_NEXT,"fopen64");
    if(secret(path)) {errno=EACCES;return NULL;}
    return fn(path,mode);
}
/* Offline test guard: only local mock servers may receive TCP/UDP. */
int connect(int fd,const struct sockaddr* addr,socklen_t n) {
    static int (*fn)(int,const struct sockaddr*,socklen_t);
    if(!fn) fn=dlsym(RTLD_NEXT,"connect");
    if(addr && addr->sa_family==AF_INET) {
        const struct sockaddr_in* v=(const struct sockaddr_in*)addr;
        if((ntohl(v->sin_addr.s_addr)>>24)!=127) {errno=ENETUNREACH;return -1;}
    } else if(addr && addr->sa_family==AF_INET6) {
        const struct sockaddr_in6* v=(const struct sockaddr_in6*)addr;
        if(!IN6_IS_ADDR_LOOPBACK(&v->sin6_addr)) {errno=ENETUNREACH;return -1;}
    }
    return fn(fd,addr,n);
}
