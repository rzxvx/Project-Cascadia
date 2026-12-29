/* kscan WORD...: search ordinary kernel memory for 32-bit words.  Reads only
 * map entries that have resident pages (device mappings have none), a page at
 * a time, through the kernel task port.  Prints each hit with its neighbours. */
#include <stdio.h>
#include <stdlib.h>
#include <mach/mach.h>
kern_return_t task_for_pid(mach_port_t, int, mach_port_t *);
kern_return_t mach_vm_region_recurse(vm_map_t, mach_vm_address_t *, mach_vm_size_t *, natural_t *, vm_region_recurse_info_t, mach_msg_type_number_t *);
kern_return_t mach_vm_read_overwrite(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t, mach_vm_size_t *);
int main(int argc, char **argv)
{
    unsigned want[16]; int nw = 0;
    for (int i = 1; i < argc && nw < 16; i++) want[nw++] = strtoul(argv[i], 0, 0);
    mach_port_t kt = 0;
    if (task_for_pid(mach_task_self(), 0, &kt) || !kt) { printf("no tfp0\n"); return 2; }
    static unsigned page[1024];
    mach_vm_address_t a = 0x80000000; unsigned hits = 0, pages = 0, fails = 0;
    for (;;) {
        mach_vm_size_t sz = 0; natural_t depth = 1;
        vm_region_submap_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(kt, &a, &sz, &depth, (vm_region_recurse_info_t)&info, &cnt)) break;
        if (!info.is_submap && info.pages_resident > 0 && (info.protection & VM_PROT_READ)) {
            for (mach_vm_address_t p = a; p < a + sz; p += 4096) {
                mach_vm_size_t got = 0;
                if (mach_vm_read_overwrite(kt, p, 4096, (mach_vm_address_t)(unsigned)page, &got) || got != 4096) { fails++; continue; }
                pages++;
                for (int i = 0; i < 1024; i++)
                    for (int k = 0; k < nw; k++)
                        if (page[i] == want[k] && hits < 200) {
                            hits++;
                            printf("%08llx = %08x :", p + 4 * i, want[k]);
                            for (int j = i - 6; j < i + 10; j++) printf(" %08x", j >= 0 && j < 1024 ? page[j] : 0);
                            printf("\n");
                        }
            }
        }
        a += sz;
        if (a >= 0xffc00000ULL) break;
    }
    printf("%u pages read, %u failed, %u hits\n", pages, fails, hits);
    return 0;
}
