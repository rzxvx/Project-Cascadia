/*
 * vxdc-test.c -- run the driver's H.264 code (apple-vxd-h264.c) in userspace
 * with vxdjob.py's memory layout, printing every slice's command stream, so
 * the two can be compared word for word (vxdc-test.sh).
 *
 *   cc -I$K -o vxdc-test vxdc-test.c $K/apple-vxd-h264.c
 *   vxdc-test STREAM.h264 > words.txt
 *
 * Output: "job N pic ID mode M flags F words W..." per slice, then
 * "order ID ID ...".  VXD_VUI=0 ignores the VUI's reorder limits, as the
 * Python model does.
 */
#include <stdio.h>
#include <stdlib.h>
#include "apple-vxd-h264.h"

#define INTRA 0x10000000u
#define CTXA 0x10080000u
#define CTXB 0x10081000u
#define BITS 0x100a2000u
#define MV0 0x100e2000u

static u32 W, H, stride, mvsize, picsize, nslot, pic0;
static u32 order[4096], norder;

static int start_pic(void *ctx, struct vxd_pic *p)
{
	struct vxd_h264 *h = ctx;
	const struct vxd_sps *s = h->cur_sps;

	if (!W) {
		W = 16 * s->width_mbs;
		H = 16 * s->height_map_units;
		stride = (W + 63) & ~63u;
		mvsize = (s->width_mbs * s->height_map_units * 128 + 0x41ff) & ~0xfffu;
		picsize = (stride * H * 3 / 2 + 0xfff) & ~0xfffu;
		nslot = 16;	/* vxdjob.py with VXD_NOPOOL */
		pic0 = MV0 + nslot * mvsize;
		h->bufs.stride = stride;
	}
	if (p->slot >= nslot) {
		fprintf(stderr, "slot %d >= %d\n", p->slot, nslot);
		exit(1);
	}
	p->y = pic0 + p->slot * picsize;
	p->c = p->y + stride * H;
	p->mv = MV0 + p->slot * mvsize;
	return 0;
}

static void output_pic(void *ctx, struct vxd_pic *p)
{
	order[norder++] = p->id;
}

static const struct vxd_h264_ops ops = { start_pic, output_pic, NULL };

int main(int argc, char **argv)
{
	static struct vxd_h264 h;
	static struct vxd_slice_job job;
	static u8 data[64 << 20];
	FILE *f = fopen(argv[1], "rb");
	size_t n, i, start, njob = 0, bitlen = 0;
	bool vui = !getenv("VXD_VUI") || atoi(getenv("VXD_VUI"));
	bool pic_has_slice = false;

	if (!f || argc < 3)
		return fprintf(stderr, "usage: vxdc-test STREAM.h264 vxd390.fw\n"), 2;
	n = fread(data, 1, sizeof(data), f);
	fclose(f);
	vxd_h264_init(&h, &ops, &h);
	{
		static u8 fw[1 << 16];
		FILE *g = fopen(argv[2], "rb");
		size_t fl = g ? fread(fw, 1, sizeof(fw), g) : 0;
		u32 x, nvlc;

		if (fl < 0x80 || fw[8] != 2)
			return fprintf(stderr, "need a format-2 vxd390.fw\n"), 1;
		x = fw[0x34] | fw[0x35] << 8 | fw[0x36] << 16 | (u32)fw[0x37] << 24;
		nvlc = fw[0x74] | fw[0x75] << 8;
		memcpy(h.const_regs, fw + x + nvlc, sizeof(h.const_regs));
	}
	h.bufs.intra = INTRA;
	h.bufs.ctx_a = CTXA;
	h.bufs.ctx_b = CTXB;

	/* NAL units: after each start code to the next */
	for (i = 0; i + 3 <= n;) {
		u32 end, len, off;
		u8 type;
		int r;

		if (!(data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)) {
			i++;
			continue;
		}
		start = i + 3;
		for (end = start; end + 3 <= n; end++)
			if (data[end] == 0 && data[end + 1] == 0 && (data[end + 2] == 1 ||
				(data[end + 2] == 0 && end + 3 < n && data[end + 3] == 1)))
				break;
		if (end + 3 > n)
			end = n;
		len = end - start;
		while (len && !data[start + len - 1])
			len--;
		type = data[start] & 0x1f;
		/* the picture's bitstream buffer as vxdjob.py builds it */
		if ((type == 1 || type == 5) && (data[start + 1] & 0x80) && pic_has_slice) {
			bitlen = 0;
			pic_has_slice = false;
		}
		bitlen += -(bitlen + 4) & 3;
		bitlen += 4;
		off = bitlen;
		bitlen += len;
		if (type == 1 || type == 5)
			pic_has_slice = true;
		r = vxd_h264_nal(&h, data + start, len, BITS + off, &job);
		if (type == 7 && !vui) {
			int k;

			for (k = 0; k < VXD_MAX_SPS; k++)
				h.sps[k].reorder_known = false;
		}
		if (r < 0) {
			fprintf(stderr, "NAL %u at %zu: %d\n", type, start, r);
			return 1;
		}
		if (r == 1) {
			u32 k;

			printf("job %zu pic %u mode %08x flags %x words", njob++, job.pic->id,
			       job.mode, job.flags);
			for (k = 0; k < job.nwords; k++)
				printf(" %08x", job.words[k]);
			printf("\n");
		}
		i = end;
	}
	vxd_h264_flush(&h);
	printf("order");
	for (i = 0; i < norder; i++)
		printf(" %u", order[i]);
	printf("\n");
	return 0;
}
