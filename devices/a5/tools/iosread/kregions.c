/* kregions: list the kernel task's VM regions (vm_region_recurse_64).
 * Query only -- reads no kernel memory.  armv7, jailbroken iOS 8.4.1. */
#include <stdio.h>
#include <mach/mach.h>
kern_return_t mach_vm_region_recurse(vm_map_t, mach_vm_address_t *, mach_vm_size_t *, natural_t *, vm_region_recurse_info_t, mach_msg_type_number_t *);
kern_return_t task_for_pid(mach_port_t, int, mach_port_t *);
int main(int argc, char **argv)
{
    mach_port_t kt = 0;
    kern_return_t kr = task_for_pid(mach_task_self(), 0, &kt);
    if (kr || !kt) { printf("task_for_pid: %s\n", mach_error_string(kr)); return 2; }
    unsigned depth0 = argc > 1 ? 1 : 0;
    mach_vm_address_t a = 0x80000000;
    int n = 0;
    for (;;) {
        mach_vm_size_t sz = 0;
        natural_t depth = depth0;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        kr = mach_vm_region_recurse(kt, &a, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt);
        if (kr) { printf("end: %s (0x%x) at %llx\n", mach_error_string(kr), kr, a); break; }
        printf("%08llx %08llx prot %d/%d tag %3u share %u submap %u depth %u off %llx obj %x pages %u ext %u\n",
               a, sz, info.protection, info.max_protection, info.user_tag,
               info.share_mode, info.is_submap, depth, info.offset, info.object_id, info.pages_resident, info.external_pager);
        if (++n > 3000) break;
        a += sz;
        if (a >= 0x100000000ULL) break;
    }
    printf("%d regions\n", n);
    return 0;
}
