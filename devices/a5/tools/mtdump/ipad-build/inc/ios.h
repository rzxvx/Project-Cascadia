/* minimal libc declarations for armv7-ios, no SDK */
typedef unsigned char uint8_t; typedef unsigned short uint16_t; typedef unsigned int uint32_t;
typedef unsigned long long uint64_t; typedef long long int64_t; typedef int int32_t;
typedef unsigned long size_t;
#define NULL ((void*)0)
typedef struct __sFILE FILE;
extern FILE *__stdoutp, *__stderrp;
#define stdout __stdoutp
#define stderr __stderrp
#define _IOLBF 1
int printf(const char *, ...);
int fprintf(FILE *, const char *, ...);
int setvbuf(FILE *, char *, int, size_t);
int atoi(const char *);
void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
unsigned int usleep(unsigned int);
unsigned int sleep(unsigned int);
int fflush(FILE *);
typedef unsigned long uintptr_t;
int putchar(int);
int puts(const char *);
