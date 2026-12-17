// Package profinspect exposes the internal colour API of the C core
// (core/src/profile/profile.h, WP-A3) to Go tests: what the camera profile and
// the file of one image resolve to, with the self-checks computed in C (a
// camera grey through stages 3 and 6, the white-balance round trip, stage 7 at
// the reported white balance). Test support only; nothing in the product
// imports it.
package profinspect

/*
#cgo CFLAGS: -I${SRCDIR}/../../include -I${SRCDIR}/../../src
#cgo LDFLAGS: -L${SRCDIR}/../../../build -lokphoto -lm -lpthread
#cgo darwin LDFLAGS: -framework Metal -framework Foundation
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "profile/profile.h"

static void put9(okp_buf *b, const char *key, const double *m, int n)
{
	okp__buf_printf(b, ",\"%s\":[", key);
	for (int i = 0; i < n; i++) okp__buf_printf(b, "%s%.17g", i ? "," : "", m[i]);
	okp__buf_puts(b, "]");
}

// Opens the file and prints everything okp__img_color resolves, as JSON.
static int profinspect_report(const char *path, okp_buf *out, okp_err *err)
{
	okp_ctx *ctx = okp_ctx_new(NULL);
	if (!ctx) return OKP_E_NOMEM;
	okp_image *img = NULL;
	int rc = okp_open_path(ctx, path, &img, err);
	if (rc != OKP_OK) {
		okp_ctx_free(ctx);
		return rc;
	}
	okp__img_color ic;
	rc = okp__img_color_init(&ic, img, NULL, err);
	if (rc == OKP_OK) {
		okp__buf_printf(out, "{\"profile\":\"%s\",\"generic\":%s,\"file_color\":%s,\"n\":%d,\"illuminants\":[%u,%u]",
		                ic.profile ? ic.profile->id : "", ic.generic ? "true" : "false",
		                ic.file_color ? "true" : "false", ic.cam.n, (unsigned)ic.cam.illuminant[0],
		                (unsigned)ic.cam.illuminant[1]);
		okp__buf_printf(out, ",\"wb_from_file\":%s,\"temp\":%.17g,\"tint\":%.17g,\"baseline_exposure\":%.17g",
		                ic.wb_from_file ? "true" : "false", ic.temp, ic.tint, ic.baseline_exposure);
		put9(out, "wb_mul", ic.wb_mul, 3);
		put9(out, "neutral", ic.neutral, 3);
		put9(out, "white_xy", ic.white_xy, 2);
		put9(out, "cam_to_work", ic.cam_to_work, 9);
		put9(out, "cm0", ic.cam.cm[0], 9);
		put9(out, "cm1", ic.cam.cm[1], 9);
		put9(out, "black", ic.levels.black, 4);
		okp__buf_printf(out, ",\"white\":%.17g,\"linear_max\":%.17g,\"black_from_file\":%s,\"white_from_file\":%s",
		                ic.levels.white, ic.levels.linear_max, ic.levels.black_from_file ? "true" : "false",
		                ic.levels.white_from_file ? "true" : "false");

		// A camera-space grey at the as-shot white through stage 3 (multipliers) and stage 6
		// (matrix): |R-G| and |B-G| relative to G, in double and as the float32 pipeline does it.
		double worst_d = 0, worst_f = 0;
		static const double levels[] = {0.002, 0.18, 0.75, 1.0, 3.5};
		for (int l = 0; l < 5; l++) {
			double bal[3], o[3];
			float mf[9], px[3], of[3];
			for (int c = 0; c < 3; c++) {
				bal[c] = levels[l] * ic.neutral[c] * ic.wb_mul[c];
				px[c] = (float)(levels[l] * ic.neutral[c]) * (float)ic.wb_mul[c];
			}
			okp__m3_vec(ic.cam_to_work, bal, o);
			for (int i = 0; i < 9; i++) mf[i] = (float)ic.cam_to_work[i];
			for (int i = 0; i < 3; i++) of[i] = mf[i * 3] * px[0] + mf[i * 3 + 1] * px[1] + mf[i * 3 + 2] * px[2];
			worst_d = fmax(worst_d, fmax(fabs(o[0] - o[1]), fabs(o[2] - o[1])) / o[1]);
			worst_f = fmax(worst_f, fmax(fabs((double)of[0] - of[1]), fabs((double)of[2] - of[1])) / of[1]);
		}
		okp__buf_printf(out, ",\"neutral_err_d\":%.3g,\"neutral_err_f\":%.3g", worst_d, worst_f);

		// multipliers -> temp / tint -> multipliers at the as-shot point (exact values, not the
		// float32 ones that are reported)
		double xy[2], t, tint, xy2[2], n2[3], rt = 0;
		okp__cam_neutral_to_xy(&ic.cam, ic.neutral, xy);
		okp__cct_from_xy(xy, &t, &tint);
		int wrc = okp__cam_white(&ic.cam, t, tint, xy2, n2, NULL);
		for (int c = 0; c < 3; c++) rt = fmax(rt, fabs(n2[c] / ic.neutral[c] - 1.0));
		okp__buf_printf(out, ",\"exact_temp\":%.17g,\"exact_tint\":%.17g,\"round_trip_rc\":%d,\"round_trip_mul\":%.3g", t, tint, wrc, rt);

		// stage 7 at the reported white balance, and one float32 step away from it
		double m[9], dev = 0;
		int ident = okp__img_color_wb(&ic, ic.temp, ic.tint, m, NULL);
		okp__img_color_wb(&ic, (double)nextafterf((float)ic.temp, 1e9f), (double)nextafterf((float)ic.tint, 1e9f), m, NULL);
		for (int i = 0; i < 9; i++) dev = fmax(dev, fabs(m[i] - (i % 4 == 0 ? 1.0 : 0.0)));
		okp__buf_printf(out, ",\"stage7_identity\":%s,\"stage7_near\":%.3g}", ident ? "true" : "false", dev);
	}
	okp_close(img);
	okp_ctx_free(ctx);
	return rc;
}

// The temperature and tint this image's camera model gives for camera multipliers r, g, b.
static int profinspect_temp_of(const char *path, double r, double g, double b, double *temp, double *tint, okp_err *err)
{
	okp_ctx *ctx = okp_ctx_new(NULL);
	if (!ctx) return OKP_E_NOMEM;
	okp_image *img = NULL;
	int rc = okp_open_path(ctx, path, &img, err);
	if (rc == OKP_OK) {
		okp__img_color ic;
		rc = okp__img_color_init(&ic, img, NULL, err);
		if (rc == OKP_OK) {
			double n[3] = {g / r, 1.0, g / b}, xy[2];
			if (okp__cam_neutral_to_xy(&ic.cam, n, xy) != 0) rc = OKP_E_INVALID;
			okp__cct_from_xy(xy, temp, tint);
		}
		okp_close(img);
	}
	okp_ctx_free(ctx);
	return rc;
}
*/
import "C"

import (
	"encoding/json"
	"fmt"
	"unsafe"
)

// Report is what the core resolves for one image (okp__img_color) plus self-checks.
type Report struct {
	Profile       string    `json:"profile"`
	Generic       bool      `json:"generic"`
	FileColor     bool      `json:"file_color"`
	N             int       `json:"n"`
	Illuminants   []int     `json:"illuminants"`
	WBFromFile    bool      `json:"wb_from_file"`
	Temp          float64   `json:"temp"`
	Tint          float64   `json:"tint"`
	Baseline      float64   `json:"baseline_exposure"`
	WBMul         []float64 `json:"wb_mul"`
	Neutral       []float64 `json:"neutral"`
	WhiteXY       []float64 `json:"white_xy"`
	CamToWork     []float64 `json:"cam_to_work"`
	CM0           []float64 `json:"cm0"`
	CM1           []float64 `json:"cm1"`
	Black         []float64 `json:"black"`
	White         float64   `json:"white"`
	LinearMax     float64   `json:"linear_max"`
	BlackFromFile bool      `json:"black_from_file"`
	WhiteFromFile bool      `json:"white_from_file"`
	NeutralErrD   float64   `json:"neutral_err_d"`
	NeutralErrF   float64   `json:"neutral_err_f"`
	ExactTemp     float64   `json:"exact_temp"`
	ExactTint     float64   `json:"exact_tint"`
	RoundTripRC   int       `json:"round_trip_rc"`
	RoundTripMul  float64   `json:"round_trip_mul"`
	Stage7Ident   bool      `json:"stage7_identity"`
	Stage7Near    float64   `json:"stage7_near"`
}

// Inspect opens a file and returns its colour report.
func Inspect(path string) (*Report, error) {
	cp := C.CString(path)
	defer C.free(unsafe.Pointer(cp))
	var buf C.okp_buf
	var cerr C.okp_err
	defer C.okp_buf_free(&buf)
	if rc := C.profinspect_report(cp, &buf, &cerr); rc != C.OKP_OK {
		return nil, fmt.Errorf("%s: %s", C.GoString(C.okp_status_name(rc)), C.GoString(&cerr.msg[0]))
	}
	var r Report
	if err := json.Unmarshal(C.GoBytes(unsafe.Pointer(buf.data), C.int(buf.len)), &r); err != nil {
		return nil, err
	}
	return &r, nil
}

// TempOf returns the temperature and tint that the camera model of the image at path gives
// for the camera multipliers r, g, b.
func TempOf(path string, r, g, b float64) (temp, tint float64, err error) {
	cp := C.CString(path)
	defer C.free(unsafe.Pointer(cp))
	var cerr C.okp_err
	var t, ti C.double
	if rc := C.profinspect_temp_of(cp, C.double(r), C.double(g), C.double(b), &t, &ti, &cerr); rc != C.OKP_OK {
		return 0, 0, fmt.Errorf("%s: %s", C.GoString(C.okp_status_name(rc)), C.GoString(&cerr.msg[0]))
	}
	return float64(t), float64(ti), nil
}
