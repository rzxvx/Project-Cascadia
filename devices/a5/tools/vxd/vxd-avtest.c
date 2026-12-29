/*
 * vxd-avtest -- decode an H.264 byte stream with libavcodec, through a given
 * decoder (h264_v4l2m2m for apple-vxd, h264 for FFmpeg's own), and write the
 * pictures as NV12 at their display size, so the two can be compared.
 *
 *   gcc -O2 -o vxd-avtest vxd-avtest.c -lavcodec -lavutil     (on the iPad)
 *   vxd-avtest CLIP.h264 h264_v4l2m2m OUT.nv12      (OUT "-": decode only)
 *
 * Prints the frame count, the size and the decode rate.
 */
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static FILE *out;
static int frames;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void put(const AVFrame *f)
{
	int w = f->width, h = f->height, y, x;

	if (!out) {			/* OUT "-": count only */
		frames++;
		return;
	}
	if (!frames)
		fprintf(stderr, "first frame: %dx%d %s\n", w, h, av_get_pix_fmt_name(f->format));
	for (y = 0; y < h; y++)
		fwrite(f->data[0] + y * f->linesize[0], 1, w, out);
	if (f->format == AV_PIX_FMT_NV12) {
		for (y = 0; y < h / 2; y++)
			fwrite(f->data[1] + y * f->linesize[1], 1, w, out);
	} else {			/* yuv420p: interleave */
		unsigned char *row = malloc(w);

		for (y = 0; y < h / 2; y++) {
			for (x = 0; x < w / 2; x++) {
				row[2 * x] = f->data[1][y * f->linesize[1] + x];
				row[2 * x + 1] = f->data[2][y * f->linesize[2] + x];
			}
			fwrite(row, 1, w, out);
		}
		free(row);
	}
	frames++;
}

static int drain(AVCodecContext *c, AVFrame *f)
{
	int r;

	while ((r = avcodec_receive_frame(c, f)) == 0) {
		put(f);
		av_frame_unref(f);
	}
	return r == AVERROR(EAGAIN) || r == AVERROR_EOF ? 0 : r;
}

int main(int argc, char **argv)
{
	const AVCodec *codec;
	AVCodecContext *c;
	AVCodecParserContext *p;
	AVPacket *pkt;
	AVFrame *f;
	unsigned char *data;
	size_t len, off = 0;
	FILE *in;
	double t0;
	int r, pkts = 0;

	if (argc < 4) {
		fprintf(stderr, "usage: %s CLIP.h264 DECODER OUT.nv12\n", argv[0]);
		return 2;
	}
	in = fopen(argv[1], "rb");
	if (!in)
		return perror(argv[1]), 1;
	fseek(in, 0, SEEK_END);
	len = ftell(in);
	fseek(in, 0, SEEK_SET);
	data = malloc(len + AV_INPUT_BUFFER_PADDING_SIZE);
	if (fread(data, 1, len, in) != len)
		return 1;
	memset(data + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
	fclose(in);
	out = strcmp(argv[3], "-") ? fopen(argv[3], "wb") : NULL;

	codec = avcodec_find_decoder_by_name(argv[2]);
	if (!codec)
		return fprintf(stderr, "no decoder %s\n", argv[2]), 1;
	c = avcodec_alloc_context3(codec);
	if (getenv("W")) {
		c->coded_width = c->width = atoi(getenv("W"));
		c->coded_height = c->height = atoi(getenv("H"));
	}
	if (avcodec_open2(c, codec, NULL) < 0)
		return fprintf(stderr, "cannot open %s\n", argv[2]), 1;
	p = av_parser_init(AV_CODEC_ID_H264);
	pkt = av_packet_alloc();
	f = av_frame_alloc();

	t0 = now();
	while (off < len) {
		uint8_t *pd;
		int ps, used = av_parser_parse2(p, c, &pd, &ps, data + off, len - off,
						pkts, pkts, 0);

		off += used;
		if (!ps)
			continue;
		pkt->data = pd;
		pkt->size = ps;
		pkt->pts = pkt->dts = pkts++;
		for (;;) {
			r = avcodec_send_packet(c, pkt);
			if (r != AVERROR(EAGAIN))
				break;
			if (drain(c, f) < 0)
				break;
		}
		if (r < 0) {
			fprintf(stderr, "send_packet: %s\n", av_err2str(r));
			break;
		}
		if ((r = drain(c, f)) < 0) {
			fprintf(stderr, "receive_frame: %s\n", av_err2str(r));
			break;
		}
	}
	/* the parser's last access unit, then the end of the stream */
	{
		uint8_t *pd;
		int ps;

		av_parser_parse2(p, c, &pd, &ps, NULL, 0, pkts, pkts, 0);
		if (ps) {
			pkt->data = pd;
			pkt->size = ps;
			pkt->pts = pkt->dts = pkts++;
			avcodec_send_packet(c, pkt);
		}
	}
	avcodec_send_packet(c, NULL);
	while ((r = avcodec_receive_frame(c, f)) == 0) {
		put(f);
		av_frame_unref(f);
	}
	fprintf(stderr, "%d packets, %d frames in %.2f s (%.1f fps)\n", pkts, frames,
		now() - t0, frames / (now() - t0));
	if (out)
		fclose(out);
	avcodec_free_context(&c);
	return 0;
}
