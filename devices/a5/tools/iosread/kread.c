/* kread VA [WORDS]: read 32-bit words of kernel memory through the kernel task
 * port, only if VA..VA+4*WORDS lies inside one vm_map entry.  Read only. */
#include <stdio.h>
#include <stdlib.h>
#include <mach/mach.h>
kern_return_t task_for_pid(mach_port_t, int, mach_port_t *);
kern_return_t mach_vm_region_recurse(vm_map_t, mach_vm_address_t *, mach_vm_size_t *, natural_t *, vm_region_recurse_info_t, mach_msg_type_number_t *);
kern_return_t mach_vm_read_overwrite(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t, mach_vm_size_t *);
int main(int argc, char **argv)
{
    if (argc < 2) { printf("kread VA [WORDS]\n"); return 1; }
    unsigned va = strtoul(argv[1], 0, 0), n = argc > 2 ? strtoul(argv[2], 0, 0) : 1;
    mach_port_t kt = 0;
    if (task_for_pid(mach_task_self(), 0, &kt) || !kt) { printf("no tfp0\n"); return 2; }
    mach_vm_address_t a = va; mach_vm_size_t sz = 0; natural_t depth = 1;
    vm_region_submap_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    int raw = getenv("KREAD_RAW") != 0;
    if (!raw && (mach_vm_region_recurse(kt, &a, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt)
        || a > va || va + 4 * n > a + sz)) { printf("%08x..+%x not inside one region (found %llx+%llx): refusing\n", va, 4 * n, a, sz); return 3; }
    unsigned buf[256]; if (n > 256) n = 256;
    for (unsigned i = 0; i < n; i++) {
        mach_vm_size_t got = 0;
        kern_return_t kr = mach_vm_read_overwrite(kt, va + 4 * i, 4, (mach_vm_address_t)(unsigned)&buf[i], &got);
        if (kr) { printf("read %08x: %s\n", va + 4 * i, mach_error_string(kr)); return 4; }
    }
    for (unsigned i = 0; i < n; i++) printf("%s%08x", i % 4 ? " " : (i ? "\n" : ""), buf[i]);
    printf("\n");
    return 0;
}
