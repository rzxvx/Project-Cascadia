/* pmudump -- the iPad 4's live PMU registers from iOS: AppleRegisterDump of the power-source service,
 * computed on request (getProperty override), so ioreg does not list it.  armv7, iOS 8.4.1.
 * Built by build-pmudump.sh (no SDK, linked on the iPad).  usage: pmudump [class] */
#include "ios.h"
typedef const void *CFTypeRef, *CFStringRef, *CFAllocatorRef, *CFDictionaryRef;
typedef void *CFMutableDictionaryRef;
typedef unsigned int io_object_t;
typedef int kern_return_t;
kern_return_t IOObjectRelease(io_object_t);
CFMutableDictionaryRef IOServiceMatching(const char *name);
io_object_t IOServiceGetMatchingService(unsigned int master, CFDictionaryRef matching);
CFTypeRef IORegistryEntryCreateCFProperty(io_object_t, CFStringRef key, CFAllocatorRef, unsigned int);
CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, unsigned int);
const uint8_t *CFDataGetBytePtr(CFTypeRef);
long CFDataGetLength(CFTypeRef);
unsigned long CFGetTypeID(CFTypeRef);
unsigned long CFDataGetTypeID(void);
void CFRelease(CFTypeRef);
extern __typeof__(&IOServiceMatching) p_IOServiceMatching;
extern __typeof__(&IOServiceGetMatchingService) p_IOServiceGetMatchingService;
extern __typeof__(&IORegistryEntryCreateCFProperty) p_IORegistryEntryCreateCFProperty;
extern __typeof__(&CFStringCreateWithCString) p_CFStringCreateWithCString;
extern __typeof__(&CFDataGetBytePtr) p_CFDataGetBytePtr;
extern __typeof__(&CFDataGetLength) p_CFDataGetLength;
extern __typeof__(&CFGetTypeID) p_CFGetTypeID;
extern __typeof__(&CFDataGetTypeID) p_CFDataGetTypeID;
extern __typeof__(&printf) p_printf;
#define IOServiceMatching (*p_IOServiceMatching)
#define IOServiceGetMatchingService (*p_IOServiceGetMatchingService)
#define IORegistryEntryCreateCFProperty (*p_IORegistryEntryCreateCFProperty)
#define CFStringCreateWithCString (*p_CFStringCreateWithCString)
#define CFDataGetBytePtr (*p_CFDataGetBytePtr)
#define CFDataGetLength (*p_CFDataGetLength)
#define CFGetTypeID (*p_CFGetTypeID)
#define CFDataGetTypeID (*p_CFDataGetTypeID)
#define printf (*p_printf)

static void dump(const char *cls, const char *key)
{
    io_object_t e = IOServiceGetMatchingService(0, IOServiceMatching(cls));
    CFTypeRef v;
    long n, i;
    const uint8_t *p;

    if(!e) {
        printf("%s: no service\n", cls);
        return;
    }
    v = IORegistryEntryCreateCFProperty(e, CFStringCreateWithCString(NULL, key, 0x08000100), NULL, 0);
    if(!v) {
        printf("%s: no %s\n", cls, key);
        return;
    }
    if(CFGetTypeID(v) != CFDataGetTypeID()) {
        printf("%s %s: not data\n", cls, key);
        return;
    }
    n = CFDataGetLength(v);
    p = CFDataGetBytePtr(v);
    printf("%s %s: %ld bytes\n", cls, key, n);
    for(i = 0; i < n; i++) {
        if(i % 16 == 0)
            printf("%s%03lx:", i ? "\n" : "", i);
        printf(" %02x", p[i]);
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    dump(argc > 1 ? argv[1] : "AppleARMPMUCharger", "AppleRegisterDump");
    return 0;
}
