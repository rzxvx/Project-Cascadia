/* k93wake -- schedule the wakes kloader hands over on.  armv7, the iPad 2's
 * jailbroken iOS, as root; `linux` (tools/k93-pcless.sh) runs it just before
 * kloader.
 *
 * kloader puts iOS to sleep and hands over to iBEC at the next wake; a wake
 * that comes before it is ready only makes it ask for sleep again.  Without
 * a wake the screen stays dark until Home is pressed or iOS wakes by itself,
 * once 13 minutes later.  These are RTC wakes through iOS's power daemon
 * (IOPMSchedulePowerEvent, type "wake"), 12 to 140 s from now and spaced
 * out, so that one of them lands after kloader's sleep.  Home still works.
 *
 *   k93wake        prints how many wakes were scheduled; exit 0 if any was
 */
#include <stdio.h>

typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFDate *CFDateRef;
typedef double CFAbsoluteTime;
typedef unsigned int CFStringEncoding;
#define kCFStringEncodingUTF8 0x08000100

extern CFAbsoluteTime CFAbsoluteTimeGetCurrent(void);
extern CFDateRef CFDateCreate(CFTypeRef allocator, CFAbsoluteTime at);
extern CFStringRef CFStringCreateWithCString(CFTypeRef allocator, const char *s,
                                             CFStringEncoding encoding);
extern void CFRelease(CFTypeRef cf);
extern int IOPMSchedulePowerEvent(CFDateRef when, CFStringRef id, CFStringRef type);

static const unsigned char after_s[] = { 12, 18, 25, 35, 50, 70, 100, 140 };

int main(void)
{
    CFStringRef type = CFStringCreateWithCString(0, "wake", kCFStringEncodingUTF8);
    CFStringRef id = CFStringCreateWithCString(0, "cascadia-linux", kCFStringEncodingUTF8);
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    unsigned i, scheduled = 0;

    if (!type || !id) {
        printf("k93wake: no wake scheduled\n");
        return 1;
    }
    for (i = 0; i < sizeof(after_s); i++) {
        CFDateRef when = CFDateCreate(0, now + after_s[i]);
        int ret;

        if (!when)
            continue;
        ret = IOPMSchedulePowerEvent(when, id, type);
        if (ret == 0)
            scheduled++;
        else
            printf("k93wake: wake at +%u s refused (0x%x)\n", after_s[i], ret);
        CFRelease(when);
    }
    CFRelease(id);
    CFRelease(type);
    printf("k93wake: %u of %u wakes scheduled, %u to %u s from now\n", scheduled,
           (unsigned)sizeof(after_s), after_s[0], after_s[sizeof(after_s) - 1]);
    return scheduled ? 0 : 1;
}
