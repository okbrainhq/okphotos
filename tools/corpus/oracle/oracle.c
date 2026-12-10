/*
 * okcorpus-oracle: LibRaw as a development-time decoder oracle (PLAN.md 4,
 * 10.1; WP-S0). Prints one JSON object describing what LibRaw 0.22 reads from
 * a RAW file, including the SHA-256 of the unpacked CFA buffer. The in-tree
 * decoder test (WP-A2) must reproduce that hash bit-exactly.
 *
 * This program only calls LibRaw's public C API; no LibRaw code is copied.
 * It is never linked into okphotos itself.
 *
 * CFA hash contract (also in tools/corpus/README.md):
 *   - buffer:  imgdata.rawdata.raw_image after libraw_unpack(), with LibRaw's
 *              default options (no DNG SDK, no RawSpeed, nothing subtracted,
 *              no opcode list applied);
 *   - layout:  sizes.raw_height rows x sizes.raw_width columns, row-major,
 *              one uint16 per photosite, rows packed with no padding (the
 *              raw_pitch padding, if any, is skipped);
 *   - bytes:   each uint16 little-endian;
 *   - values:  as LibRaw stores them (for ARW2 after the Sony tone-curve
 *              expansion; for packed DNG the stored 14-bit values);
 *   - cfa.sha256_full   hashes the whole raw_width x raw_height buffer;
 *   - cfa.sha256_active hashes the visible window: rows top_margin ..
 *              top_margin+height-1, columns left_margin .. left_margin+width-1,
 *              same serialisation.
 *
 * Usage: okcorpus-oracle [--dump-cfa OUT] FILE
 *   --dump-cfa writes the hashed full buffer to OUT, so the contract can be
 *   checked with sha256sum.
 */
#include <libraw.h>

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"

static int first_field;

/* LibRaw reports data errors (such as reading past the end of a truncated
 * file) through a callback that by default prints the file name to stderr.
 * The oracle counts them instead, so logs never carry private file names. */
struct data_errors {
	int count;
	long long first_offset;
};

static void on_data_error(void *p, const char *file, const INT64 offset)
{
	(void)file;
	struct data_errors *e = p;
	if (e->count++ == 0)
		e->first_offset = offset;
}

static void jstr(const char *s)
{
	putchar('"');
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '"': fputs("\\\"", stdout); break;
		case '\\': fputs("\\\\", stdout); break;
		case '\n': fputs("\\n", stdout); break;
		case '\r': fputs("\\r", stdout); break;
		case '\t': fputs("\\t", stdout); break;
		default:
			if (*p < 0x20)
				printf("\\u%04x", *p);
			else
				putchar(*p);
		}
	}
	putchar('"');
}

static void key(const char *k)
{
	if (!first_field)
		putchar(',');
	first_field = 0;
	printf("\n  ");
	jstr(k);
	fputs(": ", stdout);
}

static void kstr(const char *k, const char *v) { key(k); jstr(v); }
static void kint(const char *k, long long v) { key(k); printf("%lld", v); }

static void num(double v)
{
	if (isnan(v) || isinf(v))
		fputs("null", stdout);
	else
		printf("%.9g", v);
}

static void kflt(const char *k, double v) { key(k); num(v); }

static void kfarr(const char *k, const float *v, int n)
{
	key(k);
	putchar('[');
	for (int i = 0; i < n; i++) {
		if (i)
			putchar(',');
		num(v[i]);
	}
	putchar(']');
}

static void kuarr(const char *k, const unsigned *v, int n)
{
	key(k);
	putchar('[');
	for (int i = 0; i < n; i++)
		printf("%s%u", i ? "," : "", v[i]);
	putchar(']');
}

/* A matrix as an array of rows. */
static void kmat(const char *k, const float *m, int rows, int cols)
{
	key(k);
	putchar('[');
	for (int r = 0; r < rows; r++) {
		printf("%s[", r ? "," : "");
		for (int c = 0; c < cols; c++) {
			if (c)
				putchar(',');
			num(m[r * cols + c]);
		}
		putchar(']');
	}
	putchar(']');
}

/* 2x2 CFA letters at (row0, col0) in visible-area coordinates. */
static void cfa2x2(libraw_data_t *lr, int row0, int col0, char out[5])
{
	const char *cd = lr->idata.cdesc;
	for (int r = 0; r < 2; r++)
		for (int c = 0; c < 2; c++) {
			/* Offsets of 16 keep the arguments positive; the Bayer
			 * description repeats every 2 columns and 8 rows. */
			int idx = libraw_COLOR(lr, row0 + r + 16, col0 + c + 16);
			out[r * 2 + c] = (idx >= 0 && idx < 4 && cd[idx]) ? cd[idx] : '?';
		}
	out[4] = 0;
}

static void put_le16_row(sha256_ctx *h, FILE *dump, const uint16_t *row, unsigned n, uint8_t *scratch)
{
	for (unsigned i = 0; i < n; i++) {
		scratch[2 * i] = (uint8_t)(row[i] & 0xff);
		scratch[2 * i + 1] = (uint8_t)(row[i] >> 8);
	}
	if (h)
		sha256_update(h, scratch, 2 * (size_t)n);
	if (dump)
		fwrite(scratch, 1, 2 * (size_t)n, dump);
}

int main(int argc, char **argv)
{
	const char *dump_path = NULL, *path = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dump-cfa") && i + 1 < argc)
			dump_path = argv[++i];
		else if (argv[i][0] == '-') {
			fprintf(stderr, "usage: okcorpus-oracle [--dump-cfa OUT] FILE\n");
			return 2;
		} else
			path = argv[i];
	}
	if (!path) {
		fprintf(stderr, "usage: okcorpus-oracle [--dump-cfa OUT] FILE\n");
		return 2;
	}

	libraw_data_t *lr = libraw_init(0);
	if (!lr) {
		fprintf(stderr, "libraw_init failed\n");
		return 1;
	}
	/* Default options, made explicit so the contract does not drift. */
	lr->rawparams.use_rawspeed = 0;
	lr->rawparams.use_dngsdk = 0;
	struct data_errors derr = {0, -1};
	libraw_set_dataerror_handler(lr, on_data_error, &derr);

	putchar('{');
	first_field = 1;
	kstr("format", "okcorpus-oracle/1");
	kstr("libraw_version", libraw_version());
	kint("libraw_raw_options", lr->rawparams.options);

	int rc = libraw_open_file(lr, path);
	kint("open_status", rc);
	if (rc != LIBRAW_SUCCESS) {
		kstr("error", libraw_strerror(rc));
		puts("\n}");
		libraw_close(lr);
		return 0;
	}
	libraw_decoder_info_t di;
	if (libraw_get_decoder_info(lr, &di) == LIBRAW_SUCCESS && di.decoder_name) {
		kstr("decoder", di.decoder_name);
		kint("decoder_flags", di.decoder_flags);
	}
	rc = libraw_unpack(lr);
	kint("unpack_status", rc);
	if (rc != LIBRAW_SUCCESS)
		kstr("error", libraw_strerror(rc));
	kint("process_warnings", lr->process_warnings);
	kint("data_errors", derr.count);
	if (derr.count)
		kint("data_error_first_offset", derr.first_offset);

	kstr("make", lr->idata.make);
	kstr("model", lr->idata.model);
	kstr("normalized_make", lr->idata.normalized_make);
	kstr("normalized_model", lr->idata.normalized_model);
	if (lr->idata.dng_version) {
		unsigned v = lr->idata.dng_version;
		char b[32];
		snprintf(b, sizeof b, "%u.%u.%u.%u", v >> 24 & 255, v >> 16 & 255, v >> 8 & 255, v & 255);
		kstr("dng_version", b);
	}
	if (lr->makernotes.sony.SonyRawFileType != 0xffff)
		kint("sony_raw_file_type", lr->makernotes.sony.SonyRawFileType);
	if (lr->makernotes.sony.FileFormat)
		kint("sony_file_format", lr->makernotes.sony.FileFormat);

	libraw_image_sizes_t *s = &lr->sizes;
	kint("raw_width", s->raw_width);
	kint("raw_height", s->raw_height);
	kint("raw_pitch", s->raw_pitch);
	kint("width", s->width);
	kint("height", s->height);
	kint("top_margin", s->top_margin);
	kint("left_margin", s->left_margin);
	kint("flip", s->flip);
	key("raw_inset_crops");
	putchar('[');
	for (int i = 0; i < 2; i++) {
		libraw_raw_inset_crop_t *c = &s->raw_inset_crops[i];
		printf("%s{\"left\":%u,\"top\":%u,\"width\":%u,\"height\":%u}", i ? "," : "", c->cleft, c->ctop,
		       c->cwidth, c->cheight);
	}
	putchar(']');

	char filt[16];
	snprintf(filt, sizeof filt, "0x%08x", lr->idata.filters);
	kstr("filters", filt);
	kstr("cdesc", lr->idata.cdesc);
	kint("colors", lr->idata.colors);
	char pat[5];
	cfa2x2(lr, 0, 0, pat);
	kstr("cfa_active", pat); /* at (top_margin, left_margin) of the raw buffer */
	cfa2x2(lr, -(int)s->top_margin, -(int)s->left_margin, pat);
	kstr("cfa_raw", pat); /* at (0, 0) of the raw buffer */
	kint("raw_bps", lr->color.raw_bps);

	libraw_colordata_t *c = &lr->color;
	kint("black", c->black);
	kuarr("cblack", c->cblack, 6 + (int)(c->cblack[4] * c->cblack[5] < 64 ? c->cblack[4] * c->cblack[5] : 0));
	kint("maximum", c->maximum);
	kuarr("linear_max", c->linear_max, 4);
	kfarr("cam_mul", c->cam_mul, 4);
	kfarr("pre_mul", c->pre_mul, 4);
	kmat("cam_xyz", &c->cam_xyz[0][0], 4, 3);
	kmat("rgb_cam", &c->rgb_cam[0][0], 3, 4);
	kint("as_shot_wb_applied", c->as_shot_wb_applied);
	if (lr->idata.dng_version) {
		for (int i = 0; i < 2; i++) {
			char k[64];
			snprintf(k, sizeof k, "dng_illuminant_%d", i + 1);
			kint(k, c->dng_color[i].illuminant);
			snprintf(k, sizeof k, "dng_color_matrix_%d", i + 1);
			kmat(k, &c->dng_color[i].colormatrix[0][0], 4, 3);
			snprintf(k, sizeof k, "dng_forward_matrix_%d", i + 1);
			kmat(k, &c->dng_color[i].forwardmatrix[0][0], 3, 4);
			snprintf(k, sizeof k, "dng_calibration_%d", i + 1);
			kmat(k, &c->dng_color[i].calibration[0][0], 4, 4);
		}
		libraw_dng_levels_t *d = &c->dng_levels;
		kint("dng_black", d->dng_black);
		kuarr("dng_cblack", d->dng_cblack, 6);
		kuarr("dng_whitelevel", d->dng_whitelevel, 4);
		key("dng_default_crop");
		printf("[%u,%u,%u,%u]", d->default_crop[0], d->default_crop[1], d->default_crop[2], d->default_crop[3]);
		kfarr("dng_user_crop", d->user_crop, 4);
		kfarr("dng_as_shot_neutral", d->asshotneutral, 4);
		kfarr("dng_analog_balance", d->analogbalance, 4);
		kflt("dng_baseline_exposure", d->baseline_exposure);
		key("dng_raw_opcode_bytes");
		printf("[%u,%u,%u]", d->rawopcodes[0].len, d->rawopcodes[1].len, d->rawopcodes[2].len);
	}

	kflt("iso", lr->other.iso_speed);
	kflt("shutter", lr->other.shutter);
	kflt("aperture", lr->other.aperture);
	kflt("focal_len", lr->other.focal_len);
	kint("focal35", lr->lens.FocalLengthIn35mmFormat);
	kstr("lens", lr->lens.Lens);
	kstr("lens_make", lr->lens.LensMake);
	kstr("makernotes_lens", lr->lens.makernotes.Lens);
	key("makernotes_lens_id");
	printf("%llu", (unsigned long long)lr->lens.makernotes.LensID);

	/* CFA hash. */
	const uint16_t *raw = lr->rawdata.raw_image;
	key("cfa");
	if (rc != LIBRAW_SUCCESS || !raw) {
		fputs(rc != LIBRAW_SUCCESS ? "null" : "{\"layout\":\"not a single-channel CFA buffer\"}", stdout);
	} else {
		unsigned rw = s->raw_width, rh = s->raw_height, pitch = s->raw_pitch / 2;
		if (pitch < rw)
			pitch = rw;
		FILE *dump = NULL;
		if (dump_path && !(dump = fopen(dump_path, "wb"))) {
			fprintf(stderr, "%s: %s\n", dump_path, strerror(errno));
			return 1;
		}
		uint8_t *scratch = malloc(2 * (size_t)rw);
		if (!scratch)
			return 1;
		sha256_ctx full, act;
		sha256_init(&full);
		sha256_init(&act);
		uint16_t mn = 0xffff, mx = 0;
		unsigned long long sum = 0, clipped = 0, active = 0;
		unsigned top = s->top_margin, left = s->left_margin, w = s->width, h = s->height;
		/* Saturation threshold for the clipping statistic: the lower of
		 * maximum and linear_max (Sony reports 15360 there). */
		unsigned sat = c->maximum;
		if (c->linear_max[0] > 0 && c->linear_max[0] < sat)
			sat = c->linear_max[0];
		for (unsigned r = 0; r < rh; r++) {
			const uint16_t *row = raw + (size_t)r * pitch;
			put_le16_row(&full, dump, row, rw, scratch);
			for (unsigned x = 0; x < rw; x++) {
				uint16_t v = row[x];
				if (v < mn)
					mn = v;
				if (v > mx)
					mx = v;
				sum += v;
			}
			if (r >= top && r < top + h && left + w <= rw) {
				put_le16_row(&act, NULL, row + left, w, scratch);
				for (unsigned x = left; x < left + w; x++) {
					active++;
					if (row[x] >= sat)
						clipped++;
				}
			}
		}
		if (dump && fclose(dump) != 0) {
			fprintf(stderr, "%s: write failed\n", dump_path);
			return 1;
		}
		free(scratch);
		uint8_t d[32];
		char hex[65], hex2[65];
		sha256_final(&full, d);
		sha256_hex(d, hex);
		sha256_final(&act, d);
		sha256_hex(d, hex2);
		printf("{\"layout\":\"uint16le row-major raw_height x raw_width, no padding\","
		       "\"width\":%u,\"height\":%u,\"bytes\":%llu,\"sha256_full\":\"%s\","
		       "\"active\":{\"top\":%u,\"left\":%u,\"width\":%u,\"height\":%u},\"sha256_active\":\"%s\","
		       "\"min\":%u,\"max\":%u,\"sum\":%llu,\"clip_threshold\":%u,\"clipped_active\":%llu,\"clipped_fraction\":%.6f}",
		       rw, rh, 2ULL * rw * rh, hex, top, left, w, h, hex2, mn, mx, sum, sat, clipped,
		       active ? (double)clipped / (double)active : 0.0);
	}
	puts("\n}");
	libraw_close(lr);
	return 0;
}
