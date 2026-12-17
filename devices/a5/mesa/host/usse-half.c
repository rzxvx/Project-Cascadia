/*
 * SPDX-License-Identifier: MIT
 *
 * Emit short programs for usse-half.py. The first reuses the two output
 * registers as a half-float tile. Both halves must survive the readback.
 */
#include <inttypes.h>
#include <stdio.h>

#include "sgx_usse.h"

#define T(n)  usse_reg(USSE_TEMP, n)
#define PA(n) usse_reg(USSE_PA, n)
#define SA(n) usse_reg(USSE_SA, n)
#define O(n)  usse_reg(USSE_OUTPUT, n)

static void
emit(uint64_t w)
{
   printf(" %016" PRIx64, w);
}

int
main(void)
{
   printf("feedback");
   emit(usse_pack_f16(O(0), PA(2), 15));
   emit(usse_unpack_f16(T(4), O(0), 0));
   emit(usse_unpack_f16(T(6), O(0), 2));
   puts("");

   /* In-place swizzle crosses the low/high word boundary. Unwritten
    * lanes must retain their inputs. */
   const unsigned ops[] = { USSE_NMAD_ADD, USSE_NMAD_MUL, USSE_NMAD_MIN, USSE_NMAD_MAX };
   for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
      for (unsigned mask = 1; mask <= 15; mask++) {
         printf("%u_%u", i, mask);
         emit(usse_pack_f16(T(2), PA(2), 15));
         emit(usse_pack_f16(T(6), SA(4), 15));
         emit(usse_hop_ex(ops[i], T(2), mask, T(2), USSE_SW(2, 0, 3, 1), T(6), USSE_SW2_ZWZW));
         emit(usse_pack_unorm8_f16(O(0), T(2)) | USSE_END);
         puts("");
      }
   }
   return 0;
}
