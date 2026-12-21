// Goodix Tls driver for libfprint

// Copyright (C) 2021 Alexander Meiler <alex.meiler@protonmail.com>
// Copyright (C) 2021 Matthieu CHARETTE <matthieu.charette@gmail.com>
// Copyright (C) 2021 Alireza S.N. <alireza6677@gmail.com>

// This library is free software; you can redistribute it and/or
// modify it under the terms of the GNU Lesser General Public
// License as published by the Free Software Foundation; either
// version 2.1 of the License, or (at your option) any later version.

// This library is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
// Lesser General Public License for more details.

// You should have received a copy of the GNU Lesser General Public
// License along with this library; if not, write to the Free Software
// Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA

#include "fp-device.h"
#include "fp-image-device.h"
#include "fp-image.h"
#include "fpi-assembling.h"
#include "fpi-context.h"
#include "fpi-image-device.h"
#include "fpi-image.h"
#include "fpi-ssm.h"
#include "glibconfig.h"
#include "gusb/gusb-device.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#define FP_COMPONENT "goodixtls55x4"

#include <glib.h>
#include <string.h>

#include "drivers_api.h"
#include "goodix.h"
#include "goodix55x4.h"
#include "goodix_proto.h"

#include <math.h>

#define GOODIX55X4_WIDTH 108
#define GOODIX55X4_HEIGHT 88
#define GOODIX55X4_SCAN_WIDTH 108
#define GOODIX55X4_FRAME_SIZE (GOODIX55X4_WIDTH * GOODIX55X4_HEIGHT)
// For every 4 pixels there are 6 bytes and there are 8 extra start bytes and 5
// extra end
#define GOODIX55X4_RAW_FRAME_SIZE                                              \
  (GOODIX55X4_HEIGHT * GOODIX55X4_SCAN_WIDTH) / 4 * 6
#define GOODIX55X4_CAP_FRAMES 1 // Number of frames we capture per swipe

// The FDT (finger-detect) commands carry one threshold byte per detection zone
// (12 zones). Those thresholds are NOT constants: they are derived from the
// base level this particular sensor measures, which the device reports in its
// reply to FDT_MODE (4 header bytes, then one LE uint16 base per zone). The
// vendor driver sends back base >> 1 in each zone. The tables in
// fdt_switch_state_*_55X4 below were captured from one 55b4 unit; on a unit
// whose measured base is higher, the low values (0x12 in some zones) sit below
// the sensor's own noise floor, so finger detection is permanently "pressed":
// FDT_DOWN returns instantly with no finger on the plate, the driver captures
// a background frame as a fingerprint and FDT_UP then waits for a lift-off
// that never happens. Learning the per-unit thresholds fixes both directions.
#define GOODIX55X4_FDT_ZONES 12
#define GOODIX55X4_FDT_PAYLOAD_LEN (2 + GOODIX55X4_FDT_ZONES * 2)
#define GOODIX55X4_FDT_REPLY_HDR 4
// Below this a reported base cannot be a real measurement (and the derived
// threshold would be so low that the sensor fires constantly): reject the
// whole reply and keep the compiled-in fallback tables.
#define GOODIX55X4_FDT_MIN_BASE 0x40
// A genuine per-zone measurement is fairly flat (measured units: 352-410). A
// reply whose zones span more than this factor is not a measurement table and
// must not replace the built-in one. `GOODIX55X4_FDT_LEARN=0` disables learning
// entirely and keeps the built-in tables, for diagnostics.
#define GOODIX55X4_FDT_MAX_SPREAD 4

// Backstop against a sensor whose FDT still reports a touch with nothing on
// the plate: a captured frame is compared against the calibration background
// and rejected while it is indistinguishable from it. Mean per-pixel absolute
// difference (12-bit pixels). Field-measured on 55x4 hardware: idle plate 4-5,
// real contact 750+, so 300 has margin on both sides. Overridable at runtime
// (`GOODIX55X4_TOUCH_DIFF=200 systemctl restart fprintd`) for dry skin or a
// sensor with a different noise floor.
#define GOODIX55X4_TOUCH_DIFF_DEFAULT 300.0
#define GOODIX55X4_TOUCH_POLL_MAX 100
#define GOODIX55X4_TOUCH_POLL_DELAY_MS 100

typedef unsigned short Goodix55X4Pix;

struct _FpiDeviceGoodixTls55X4 {
  FpiDeviceGoodixTls parent;

  guint8 *otp;

  GSList *frames;
  FpiSsm *scan_ssm;
  gboolean deactivating;

  Goodix55X4Pix empty_img[GOODIX55X4_FRAME_SIZE];
  // The background frame barely changes within an activation, so capture it
  // once and reuse it rather than re-reading a full frame before every scan.
  gboolean empty_img_valid;
  // TRUE once the device is fully activated (chip enabled, MCU configured, TLS
  // session up) and being kept warm. While warm, deactivate completes
  // immediately and the next activate skips the whole activate sequence plus
  // the TLS handshake -- that down-up cycle was ~3s on every pam_fprintd retry.
  //
  // Cleared on device open/close and, crucially, whenever a scan fails. A warm
  // session goes stale when the sensor re-enumerates after idle, and without
  // that reset every later scan takes the warm path and fails instantly,
  // forever. Clearing it on failure costs one cold re-activate and self-heals.
  gboolean active;

  // Number of PSK (re)provisioning write attempts in the current activation.
  // Bounds the write -> read-back -> retry loop in check_psk_write().
  guint psk_write_attempts;

  // Per-zone finger-detect thresholds measured from this sensor (see
  // GOODIX55X4_FDT_ZONES above). Valid once an FDT_MODE reply has been parsed.
  guint8 fdt_thresholds[GOODIX55X4_FDT_ZONES];
  gboolean fdt_thresholds_valid;

  // Frames rejected by the host-side finger check in the current scan.
  guint touch_poll_attempts;
  GSource *touch_poll_source;
};

G_DECLARE_FINAL_TYPE(FpiDeviceGoodixTls55X4, fpi_device_goodixtls55x4, FPI,
                         DEVICE_GOODIXTLS55X4, FpiDeviceGoodixTls);

G_DEFINE_TYPE(FpiDeviceGoodixTls55X4, fpi_device_goodixtls55x4,
              FPI_TYPE_DEVICE_GOODIXTLS);

static void goodix55X4_reset_state(FpiDeviceGoodixTls55X4 *self) {}

// ---- ACTIVE SECTION START ----

enum activate_states {
  ACTIVATE_READ_AND_NOP,
  ACTIVATE_ENABLE_CHIP,
  ACTIVATE_NOP,
  ACTIVATE_CHECK_FW_VER,
  ACTIVATE_CHECK_PSK,
  ACTIVATE_WRITE_PSK,
  ACTIVATE_RESET,
  ACTIVATE_SET_MCU_IDLE,
  ACTIVATE_SET_MCU_CONFIG,
  ACTIVATE_NUM_STATES,
};

static void check_none(FpDevice *dev, gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_firmware_version(FpDevice *dev, gchar *firmware,
                                   gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device firmware: \"%s\"", firmware);
  g_print("%s\n", firmware);

  if (!g_str_has_prefix(firmware, GOODIX_55X4_FIRMWARE_PREFIX) &&
      !g_str_has_prefix(firmware, GOODIX_55X4_FIRMWARE_PREFIX_3208)) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device firmware: \"%s\"", firmware);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  /* Stock Lenovo universal firmware (>= 10060, e.g. 10062/10063) drops the
   * TLS session if sent 0xd4 after the handshake. */
  const char *rev_str = strstr(firmware, "_APP_");
  gboolean skip_tls_confirm = FALSE;
  if (rev_str != NULL) {
    guint64 rev = g_ascii_strtoull(rev_str + 5, NULL, 10);
    if (rev >= 10060)
      skip_tls_confirm = TRUE;
  }
  goodix_set_skip_tls_established(dev, skip_tls_confirm);

  fpi_ssm_next_state(user_data);
}

static void check_reset(FpDevice *dev, gboolean success, guint16 number,
                        gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (!success) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to reset device");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device reset number: %d", number);

  if (number != GOODIX_55X4_RESET_NUMBER) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device reset number: %d", number);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_preset_psk_read(FpDevice *dev, gboolean success,
                                  guint32 flags, guint8 *psk, guint16 length,
                                  gpointer user_data, GError *error) {
  g_autofree gchar *psk_str = data_to_str(psk, length);

  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (!success) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to read PSK from device");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device PSK: 0x%s", psk_str);
  fp_dbg("Device PSK flags: 0x%08x", flags);

  if (flags != GOODIX_55X4_PSK_FLAGS) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device PSK flags: 0x%08x", flags);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (length != sizeof(goodix_55x4_psk_0)) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device PSK: 0x%s", psk_str);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (memcmp(psk, goodix_55x4_psk_0, sizeof(goodix_55x4_psk_0)) == 0) {
    /* Device already provisioned with the expected PMK hash; skip the write. */
    fpi_ssm_jump_to_state(user_data, ACTIVATE_RESET);
    return;
  }

  /* Reached after a write in this activation (read-back mismatch): fail the
   * activation after a bounded number of attempts instead of looping. */
  if (FPI_DEVICE_GOODIXTLS55X4(dev)->psk_write_attempts >=
      GOODIX_55X4_MAX_PSK_WRITE_ATTEMPTS) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "PSK provisioning failed: sensor hash still mismatched after "
                "%u write attempts",
                FPI_DEVICE_GOODIXTLS55X4(dev)->psk_write_attempts);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  /* Device was provisioned with a different PSK (e.g. by Windows). Fall through
   * to ACTIVATE_WRITE_PSK to (re)provision it with the known white-box PSK so
   * the all-zeros TLS-PSK handshake will succeed. */
  fp_warn("Device PSK 0x%s does not match expected; will write known PSK to "
          "(re)provision the sensor", psk_str);
  fpi_ssm_next_state(user_data);
}

static void check_psk_write(FpDevice *dev, gboolean success, gpointer user_data,
                            GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }
  if (!success) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to write PSK to device");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }
  fp_info("Device PSK (re)provisioned successfully; verifying read-back");
  /* Read the hash back: a match jumps to ACTIVATE_RESET, a mismatch lands on
   * the bounded retry/fail path in check_preset_psk_read(). */
  fpi_ssm_jump_to_state(user_data, ACTIVATE_CHECK_PSK);
}
static void check_idle(FpDevice *dev, gpointer user_data, GError *err) {

  if (err) {
    fpi_ssm_mark_failed(user_data, err);
    return;
  }
  fpi_ssm_next_state(user_data);
}
static void check_sleep_realtek(FpDevice *dev, gboolean success, gpointer user_data, GError *err) {

  if (err) {
    fpi_ssm_mark_failed(user_data, err);
    return;
  }
  if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to put into sleep mode (realtek)"));
    return;
  } else {
    g_print("Device is now on sleep\n");
  }
  fpi_ssm_next_state(user_data);
}
static void check_config_upload(FpDevice *dev, gboolean success,
                                gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
  } else if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to upload mcu config"));
  } else {
    fpi_ssm_next_state(user_data);
  }
}
static void check_powerdown_scan_freq(FpDevice *dev, gboolean success,
                                      gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
  } else if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to set powerdown freq"));
  } else {
    // goodix_send_mcu_get_pov_image(dev, check_mcu_pov_image, user_data);
  }
}

static void check_mcu_pov_image(FpDevice *dev, gboolean success,
                                gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
  } else if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to set powerdown freq"));
  } else {
    fpi_ssm_next_state(user_data);
  }
}

static void activate_run_state(FpiSsm *ssm, FpDevice *dev) {

  switch (fpi_ssm_get_cur_state(ssm)) {
  case ACTIVATE_READ_AND_NOP:
    g_print("Read and NO OP\n");
    // Nop seems to clear the previous command buffer. But we are
    // unable to do so.
    goodix_start_read_loop(dev);
    goodix_send_nop(dev, check_none, ssm);
    break;

  case ACTIVATE_ENABLE_CHIP:
    g_print("Enable Chip\n");
    goodix_send_enable_chip(dev, TRUE, check_none, ssm);
    break;

  case ACTIVATE_NOP:
    g_print("NO OP\n");
    goodix_send_nop(dev, check_none, ssm);
    break;

  case ACTIVATE_CHECK_FW_VER:
    g_print("Checking FW\n");
    goodix_send_firmware_version(dev, check_firmware_version, ssm);
    break;

  case ACTIVATE_CHECK_PSK:
    g_print("Checking PSK\n");
    goodix_send_preset_psk_read(dev, GOODIX_55X4_PSK_FLAGS, 32,
                                check_preset_psk_read, ssm);
    break;

  case ACTIVATE_WRITE_PSK:
    g_print("Writing PSK\n");
    FPI_DEVICE_GOODIXTLS55X4(dev)->psk_write_attempts++;
    goodix_send_preset_psk_write(dev, GOODIX_55X4_PSK_WRITE_FLAGS,
                                 goodix_55x4_psk_white_box,
                                 sizeof(goodix_55x4_psk_white_box), NULL,
                                 check_psk_write, ssm);
    break;

  case ACTIVATE_RESET:
    g_print("Reset Device\n");
    goodix_send_reset(dev, TRUE, 20, check_reset, ssm);
    break;

  case ACTIVATE_SET_MCU_IDLE:
    g_print("Device IDLE\n");
    goodix_send_mcu_switch_to_idle_mode(dev, 20, check_idle, ssm);
    break;

    // case ACTIVATE_SET_ODP:
    //     goodix_send_read_otp(dev, read_otp_callback, ssm);
    //     break;

  case ACTIVATE_SET_MCU_CONFIG:
    g_print("Uploading Device Config\n");
    goodix_send_upload_config_mcu(dev, goodix_55x4_config,
                                  sizeof(goodix_55x4_config), NULL,
                                  check_config_upload, ssm);
    break;

    // case ACTIVATE_SET_POWERDOWN_SCAN_FREQUENCY:
    //     g_print("Powerdown Scan Freq\n");
    //     /*goodix_send_set_powerdown_scan_frequency(
    //         dev, 100, check_powerdown_scan_freq, ssm);*/
    //     //goodix_send_drv_state(dev, check_powerdown_scan_freq, ssm);
    //     fpi_ssm_next_state(ssm);
    //     break;
  }
}

static void tls_activation_complete(FpDevice *dev, gpointer user_data,
                                    GError *error) {
  if (error) {
    fp_err("failed to complete tls activation: %s", error->message);
    fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
    return;
  }
  FpImageDevice *image_dev = FP_IMAGE_DEVICE(dev);

  // TLS session is up: mark the device warm so retries within this claim skip
  // the handshake until it is closed or a scan fails.
  FPI_DEVICE_GOODIXTLS55X4(dev)->active = TRUE;

  fpi_image_device_activate_complete(image_dev, error);
}

static void activate_complete(FpiSsm *ssm, FpDevice *dev, GError *error) {
  G_DEBUG_HERE();
  if (!error)
    goodix_tls(dev, tls_activation_complete, NULL);
  else {
    fp_err("failed during activation: %s (code: %d)", error->message,
           error->code);
    fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
  }
}

// ---- ACTIVE SECTION END ----

// -----------------------------------------------------------------------------

// ---- SCAN SECTION START ----

enum SCAN_STAGES {
  SCAN_STAGE_CALIBRATE,
  SCAN_STAGE_SWITCH_TO_FDT_MODE,
  SCAN_STAGE_SWITCH_TO_FDT_DOWN,
  SCAN_STAGE_GET_IMG,
  SCAN_STAGE_SWITCH_TO_FDT_MODE2,
  SCAN_STAGE_SWITCH_TO_FDT_UP_NO_REPLY,
  SCAN_STAGE_SWITCH_TO_FDT_UP,
//  SCAN_STAGE_SWITCH_TO_SLEEP_MODE,
//  SCAN_STAGE_SWITCH_TO_SLEEP_MODE_REALTEK,
  SCAN_STAGE_SWITCH_TO_FDT_DONE,
  SCAN_STAGE_NUM,
};

enum SLEEP_STAGES {
  SLEEP_STAGE_SWITCH_TO_SLEEP_MODE,
  SLEEP_STAGE_SWITCH_TO_SLEEP_MODE_REALTEK,
  SLEEP_STAGE_DEACTIVATE,
  SLEEP_STAGE_NUM,
};


static void check_none_cmd(FpDevice *dev, guint8 *data, guint16 len,
                           gpointer ssm, GError *err) {
  if (err) {
    g_print("CHECK NONE FAILED\n");
    fpi_ssm_mark_failed(ssm, err);
    return;
  }
  g_print("CHECK NONE SUCCESS\n");
  fpi_ssm_next_state(ssm);
}

/**
 * @brief Learn this sensor's per-zone finger-detect thresholds.
 *
 * The reply to FDT_MODE carries the base level the sensor currently measures
 * per detection zone: 4 header bytes, then one LE uint16 per zone. The vendor
 * driver answers with base >> 1 as the threshold, byte-exact against a USB
 * capture of the stock driver. Only accepted while no threshold is valid yet,
 * i.e. on the first FDT_MODE of an activation, before a finger is on the
 * plate; later replies are taken through a loaded plate and would inflate the
 * thresholds until detection stops firing entirely.
 */
static void learn_fdt_thresholds(FpiDeviceGoodixTls55X4 *self,
                                 const guint8 *data, guint16 len) {
  guint8 thresholds[GOODIX55X4_FDT_ZONES];
  guint16 min_base = 0xffff, max_base = 0;

  if (self->fdt_thresholds_valid)
    return;
  if (g_strcmp0(g_getenv("GOODIX55X4_FDT_LEARN"), "0") == 0)
    return;
  if (data == NULL ||
      len < GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2) {
    fp_warn("FDT: reply too short (%u B), keeping the built-in thresholds",
            len);
    return;
  }

  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i) {
    const guint8 *p = data + GOODIX55X4_FDT_REPLY_HDR + i * 2;
    guint16 base = (guint16)p[0] | ((guint16)p[1] << 8);
    guint thr;

    if (base < GOODIX55X4_FDT_MIN_BASE) {
      fp_warn("FDT: implausible base 0x%04x in zone %d, keeping the built-in "
              "thresholds", base, i);
      return;
    }
    if (base < min_base)
      min_base = base;
    if (base > max_base)
      max_base = base;
    thr = base >> 1;
    // Masking would wrap silently: a unit reporting bases near 0x1ff is only
    // ~20% away from the 8-bit field, so saturate and say so.
    if (thr > 0xff) {
      fp_warn("FDT zone %d base 0x%04x exceeds the 8-bit threshold field", i,
              base);
      thr = 0xff;
    }
    thresholds[i] = (guint8)thr;
  }

  if (max_base > min_base * GOODIX55X4_FDT_MAX_SPREAD) {
    fp_warn("FDT: bases 0x%04x..0x%04x are not a per-zone measurement, keeping "
            "the built-in thresholds", min_base, max_base);
    return;
  }

  memcpy(self->fdt_thresholds, thresholds, sizeof(self->fdt_thresholds));
  self->fdt_thresholds_valid = TRUE;
  fp_dbg("FDT thresholds learned from sensor: %02x %02x %02x %02x %02x %02x "
         "%02x %02x %02x %02x %02x %02x",
         thresholds[0], thresholds[1], thresholds[2], thresholds[3],
         thresholds[4], thresholds[5], thresholds[6], thresholds[7],
         thresholds[8], thresholds[9], thresholds[10], thresholds[11]);
}

/**
 * @brief Build an FDT command payload from the learned thresholds.
 * @param kind 0x0c = wait-for-touch, 0x0d = mode/baseline, 0x0e = wait-for-lift
 */
static void build_fdt_payload(FpiDeviceGoodixTls55X4 *self, guint8 kind,
                              guint8 out[GOODIX55X4_FDT_PAYLOAD_LEN]) {
  out[0] = kind;
  out[1] = 0x01;
  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i) {
    out[2 + i * 2] = 0x80;
    out[3 + i * 2] = self->fdt_thresholds[i];
  }
}

// FDT_MODE's reply is where the sensor reports its measured bases.
static void check_fdt_mode_cmd(FpDevice *dev, guint8 *data, guint16 len,
                               gpointer ssm, GError *err) {
  if (!err)
    learn_fdt_thresholds(FPI_DEVICE_GOODIXTLS55X4(dev), data, len);
  check_none_cmd(dev, data, len, ssm, err);
}

static unsigned char get_pix(struct fpi_frame_asmbl_ctx *ctx,
                             struct fpi_frame *frame, unsigned int x,
                             unsigned int y) {
  return frame->data[x + y * GOODIX55X4_WIDTH];
}

// Bitdepth is 12, but we have to fit it in a byte
static unsigned char squash(int v) { return v / 16; }

static void decode_frame(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                         const guint8 *raw_frame) {

  Goodix55X4Pix uncropped[GOODIX55X4_SCAN_WIDTH * GOODIX55X4_HEIGHT];
  Goodix55X4Pix *pix = uncropped;
  for (int i = 0; i < GOODIX55X4_RAW_FRAME_SIZE; i += 6) {
    const guint8 *chunk = raw_frame + i;
    *pix++ = ((chunk[0] & 0xf) << 8) + chunk[1];
    *pix++ = (chunk[3] << 4) + (chunk[0] >> 4);
    *pix++ = ((chunk[5] & 0xf) << 8) + chunk[2];
    *pix++ = (chunk[4] << 4) + (chunk[5] >> 4);
  }

  for (int y = 0; y != GOODIX55X4_HEIGHT; ++y) {
    for (int x = 0; x != GOODIX55X4_WIDTH; ++x) {
      const int idx = x + y * GOODIX55X4_SCAN_WIDTH;
      frame[x + y * GOODIX55X4_WIDTH] = uncropped[idx];
    }
  }
}
static int goodix_cmp_short(const void *a, const void *b) {
  return (int)(*(short *)a - *(short *)b);
}

static void rotate_frame(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE]) {
  Goodix55X4Pix buff[GOODIX55X4_FRAME_SIZE];

  for (int y = 0; y != GOODIX55X4_HEIGHT; ++y) {
    for (int x = 0; x != GOODIX55X4_WIDTH; ++x) {
      buff[x * GOODIX55X4_WIDTH + y] = frame[x + y * GOODIX55X4_WIDTH];
    }
  }
  memcpy(frame, buff, GOODIX55X4_FRAME_SIZE);
}
static void squash_frame(Goodix55X4Pix *frame, guint8 *squashed) {
  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    squashed[i] = squash(frame[i]);
  }
}
/**
 * @brief Squashes the 12 bit pixels of a raw frame into the 4 bit pixels used
 * by libfprint.
 * @details Borrowed from the elan driver. We reduce frames to
 * within the max and min.
 *
 * @param frame
 * @param squashed
 */
static void squash_frame_linear(Goodix55X4Pix *frame, guint8 *squashed) {
  Goodix55X4Pix min = 0xffff;
  Goodix55X4Pix max = 0;

  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    const Goodix55X4Pix pix = frame[i];
    if (pix < min) {
      min = pix;
    }
    if (pix > max) {
      max = pix;
    }
  }

  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    const Goodix55X4Pix pix = frame[i];
    if (pix - min == 0 || max - min == 0) {
      squashed[i] = 0;
    } else {
      squashed[i] = (pix - min) * 0xff / (max - min);
    }
  }
}

/**
 * @brief Subtracts the background from the frame
 *
 * @param frame
 * @param background
 */
static gboolean
postprocess_frame(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                  Goodix55X4Pix background[GOODIX55X4_FRAME_SIZE]) {
  int sum = 0;
  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    Goodix55X4Pix *og_px = frame + i;
    Goodix55X4Pix bg_px = background[i];
    if (bg_px > *og_px) {
      *og_px = bg_px - *og_px;
    } else {
      *og_px -= bg_px;
    }

    sum += *og_px;
  }
  if (sum == 0) {
    fp_warn("frame darker than background, finger on scanner during "
            "calibration?");
  }
  return sum != 0;
}

typedef struct _frame_processing_info {
  FpiDeviceGoodixTls55X4 *dev;
  GSList **frames;

} frame_processing_info;

/**
 * @brief Mean per-pixel absolute difference between a frame and the background.
 */
static double frame_diff_score(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                               Goodix55X4Pix background[GOODIX55X4_FRAME_SIZE]) {
  guint64 sum = 0;

  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i)
    sum += ABS((int)frame[i] - (int)background[i]);
  return (double)sum / GOODIX55X4_FRAME_SIZE;
}

static double touch_diff_threshold(void) {
  const gchar *env = g_getenv("GOODIX55X4_TOUCH_DIFF");
  gchar *end = NULL;
  double value;

  if (env == NULL || *env == '\0')
    return GOODIX55X4_TOUCH_DIFF_DEFAULT;
  value = g_ascii_strtod(env, &end);
  if (end == env || *end != '\0' || value <= 0.0) {
    fp_warn("ignoring invalid GOODIX55X4_TOUCH_DIFF='%s'", env);
    return GOODIX55X4_TOUCH_DIFF_DEFAULT;
  }
  return value;
}

static void process_frame(Goodix55X4Pix *raw_frame,
                          frame_processing_info *info) {
  struct fpi_frame *frame =
      g_malloc(GOODIX55X4_FRAME_SIZE + sizeof(struct fpi_frame));
  postprocess_frame(raw_frame, info->dev->empty_img);
  squash_frame_linear(raw_frame, frame->data);

  *(info->frames) = g_slist_append(*(info->frames), frame);
}

static void save_frame(FpiDeviceGoodixTls55X4 *self, guint8 *raw) {
  Goodix55X4Pix *frame = malloc(GOODIX55X4_FRAME_SIZE * sizeof(Goodix55X4Pix));
  decode_frame(frame, raw);
  self->frames = g_slist_append(self->frames, frame);
}

static void cancel_touch_poll(FpiDeviceGoodixTls55X4 *self) {
  if (self->touch_poll_source == NULL)
    return;
  g_source_destroy(self->touch_poll_source);
  self->touch_poll_source = NULL;
}

static void retry_touch_poll(FpDevice *dev, gpointer user_data) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  self->touch_poll_source = NULL;
  // The scan may have been torn down (deactivate/cancel) while we waited.
  if (self->scan_ssm == NULL)
    return;
  fpi_ssm_jump_to_state(user_data, SCAN_STAGE_SWITCH_TO_FDT_MODE);
}

static void scan_on_read_img(FpDevice *dev, guint8 *data, guint16 len,
                             gpointer ssm, GError *err) {
  g_print("SCAN_ON_READ_IMG\n");
  if (err) {
    fpi_ssm_mark_failed(ssm, err);
    return;
  }

  if (len < GOODIX55X4_RAW_FRAME_SIZE) {
    fpi_ssm_mark_failed(ssm, fpi_device_error_new_msg(
        FP_DEVICE_ERROR_PROTO, "Truncated fingerprint frame: %u bytes", len));
    return;
  }

  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  // The MCU's FDT reply is not trustworthy on every unit (wrong per-sensor
  // thresholds, or firmware that answers FDT_DOWN immediately). Before a frame
  // is treated as a touch, check that it differs from the calibration
  // background at all; re-arm FDT and poll if it does not.
  if (self->empty_img_valid) {
    Goodix55X4Pix candidate[GOODIX55X4_FRAME_SIZE];
    double diff, threshold;

    decode_frame(candidate, data);
    diff = frame_diff_score(candidate, self->empty_img);
    threshold = touch_diff_threshold();
    if (diff < threshold) {
      if (++self->touch_poll_attempts >= GOODIX55X4_TOUCH_POLL_MAX) {
        fp_warn("no finger on the plate after %u polls (diff %.1f < %.1f)",
                self->touch_poll_attempts, diff, threshold);
        self->touch_poll_attempts = 0;
        fpi_ssm_mark_failed(ssm,
                            fpi_device_retry_new(FP_DEVICE_RETRY_GENERAL));
        return;
      }
      fp_dbg("no finger on the plate (diff %.1f < %.1f), re-arming", diff,
             threshold);
      self->touch_poll_source = fpi_device_add_timeout(
          dev, GOODIX55X4_TOUCH_POLL_DELAY_MS, retry_touch_poll, ssm, NULL);
      return;
    }
    self->touch_poll_attempts = 0;
  }

  fpi_image_device_report_finger_status(FP_IMAGE_DEVICE(dev), TRUE);
  save_frame(self, data);
  if (g_slist_length(self->frames) <= GOODIX55X4_CAP_FRAMES) {
    fpi_ssm_jump_to_state(ssm, SCAN_STAGE_SWITCH_TO_FDT_MODE);
  } else {
    GSList *raw_frames = g_slist_nth(self->frames, 1);

    FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);
    struct fpi_frame_asmbl_ctx assembly_ctx;
    assembly_ctx.frame_width = GOODIX55X4_WIDTH;
    assembly_ctx.frame_height = GOODIX55X4_HEIGHT;
    assembly_ctx.image_width = GOODIX55X4_WIDTH * 1;
    assembly_ctx.get_pixel = get_pix;

    GSList *frames = NULL;
    frame_processing_info pinfo = {.dev = self, .frames = &frames};

    g_slist_foreach(raw_frames, (GFunc)process_frame, &pinfo);
    frames = g_slist_reverse(frames);

    g_print("MOVEMENT EST\n");
    fpi_do_movement_estimation(&assembly_ctx, frames);
    g_print("MOVEMENT EST DOOONEE\n");
    FpImage *img = fpi_assemble_frames(&assembly_ctx, frames);

    g_slist_free_full(frames, g_free);
    g_slist_free_full(self->frames, g_free);
    self->frames = g_slist_alloc();

    g_print("Signal IMG Capture\n");
    fpi_image_device_image_captured(img_dev, img);
    // save_image_to_pgm(img, "finger.pgm");

    g_print("Next State\n");
    fpi_ssm_next_state(ssm);
  }
}

gboolean save_image_to_pgm2(guchar *data, const char *path) {
  FILE *fd = fopen(path, "w");
  size_t write_size = 7656;
  int r;

  if (!fd) {
    g_warning("could not open '%s' for writing: %d", path, errno);
    return FALSE;
  }

  r = fprintf(fd, "P2\n%d %d\n255\n", GOODIX55X4_WIDTH, GOODIX55X4_HEIGHT);
  if (r < 0) {
    fclose(fd);
    g_critical("pgm header write failed, error %d", r);
    return FALSE;
  }

  for (int i = 0; i < write_size; i += 1) {
    r = fprintf(fd, "%d\n", data[i]);
    if (r < 0)
      {
        fclose (fd);
        g_critical ("fprintf failed at byte %d", i);
        return FALSE;
      }
  }
  fclose(fd);
  g_debug("written to '%s'", path);

  return TRUE;
}

// DEBUG-only: writes PGM image files. Wrapped in #ifdef to prevent
// accidental use in production builds. Only enabled for local debugging.
#ifdef GOODIX_DEBUG_IMAGES

gboolean save_image_to_pgm(FpImage *img, const char *path) {
  FILE *fd = fopen(path, "w");
  size_t write_size;
  const guchar *data = fp_image_get_data(img, &write_size);
  int r;

  if (!fd) {
    g_warning("could not open '%s' for writing: %d", path, errno);
    return FALSE;
  }

  r = fprintf(fd, "P5 %d %d 255\n", fp_image_get_width(img),
              fp_image_get_height(img));
  if (r < 0) {
    fclose(fd);
    g_critical("pgm header write failed, error %d", r);
    return FALSE;
  }

  r = fwrite(data, 1, write_size, fd);
  if (r < write_size) {
    fclose(fd);
    g_critical("short write (%d)", r);
    return FALSE;
  }

  fclose(fd);
  g_debug("written to '%s'", path);

  return TRUE;
}

#endif /* GOODIX_DEBUG_IMAGES */

enum scan_empty_img_state {
  SCAN_EMPTY_GET_IMG,

  SCAN_EMPTY_NUM,
};

static void on_scan_empty_img(FpDevice *dev, guint8 *data, guint16 length,
                              gpointer ssm, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(ssm, error);
    return;
  }
  if (length < GOODIX55X4_RAW_FRAME_SIZE) {
    fpi_ssm_mark_failed(ssm, fpi_device_error_new_msg(
        FP_DEVICE_ERROR_PROTO, "Truncated background frame: %u bytes", length));
    return;
  }
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  decode_frame(self->empty_img, data);
  self->empty_img_valid = TRUE;
  // FpImage *bgk = fp_image_new(GOODIX55X4_WIDTH, GOODIX55X4_HEIGHT);
  // squash_frame(self->empty_img, bgk->data);
  // save_image_to_pgm(bgk, "./background.pgm");
  fpi_ssm_next_state(ssm);
}
static void scan_empty_run(FpiSsm *ssm, FpDevice *dev) {

  switch (fpi_ssm_get_cur_state(ssm)) {

  case SCAN_EMPTY_GET_IMG:
    goodix_tls_read_image(dev, on_scan_empty_img, ssm);
    break;
  }
}

static void scan_empty_img(FpDevice *dev, FpiSsm *ssm) {
  fpi_ssm_start_subsm(ssm, fpi_ssm_new(dev, scan_empty_run, SCAN_EMPTY_NUM));
}

static void scan_get_img(FpDevice *dev, FpiSsm *ssm) {
  goodix_tls_read_image(dev, scan_on_read_img, ssm);
}

const guint8 fdt_switch_state_mode_55X4[] = {
    0x0d, 0x01, 0x80, 0x12, 0x80, 0xaf, 0x80, 0x9a, 0x80,
    0x87, 0x80, 0x12, 0x80, 0xa8, 0x80, 0x95, 0x80, 0x81,
    0x80, 0x12, 0x80, 0xa7, 0x80, 0x98, 0x80, 0x84};

const guint8 fdt_switch_state_mode2_55X4[] = {
    0x0d, 0x01, 0x80, 0xb3, 0x80, 0xc6, 0x80, 0xbc, 0x80,
    0xa8, 0x80, 0xb9, 0x80, 0xca, 0x80, 0xc2, 0x80, 0xab,
    0x80, 0xb7, 0x80, 0xc6, 0x80, 0xbc, 0x80, 0xa6};

const guint8 fdt_switch_state_down_55X4[] = {
    0x0c, 0x01, 0x80, 0xb1, 0x80, 0xc6, 0x80, 0xbc, 0x80,
    0xa6, 0x80, 0xb9, 0x80, 0xca, 0x80, 0xc2, 0x80, 0xab,
    0x80, 0xb7, 0x80, 0xc7, 0x80, 0xbc, 0x80, 0xa7};

const guint8 fdt_switch_state_up_55X4[] = {
    0x0e, 0x01, 0x80, 0x92, 0x80, 0x9d, 0x80, 0x93, 0x80,
    0x92, 0x80, 0x97, 0x80, 0x9e, 0x80, 0xa0, 0x80, 0x8e,
    0x80, 0xab, 0x80, 0xa5, 0x80, 0xb0, 0x80, 0x12};

static void scan_run_state(FpiSsm *ssm, FpDevice *dev) {
  FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);

  switch (fpi_ssm_get_cur_state(ssm)) {
  case SCAN_STAGE_CALIBRATE:
    if (FPI_DEVICE_GOODIXTLS55X4(dev)->empty_img_valid) {
      // Reuse the cached background frame instead of the slow recapture.
      fpi_ssm_next_state(ssm);
    } else {
      scan_empty_img(dev, ssm);
    }
    break;
  case SCAN_STAGE_SWITCH_TO_FDT_MODE:
    g_print("SWITCH TO FDT MODE\n");
    goodix_send_mcu_switch_to_fdt_mode(
        dev, (guint8 *)fdt_switch_state_mode_55X4,
        sizeof(fdt_switch_state_mode_55X4), NULL, check_fdt_mode_cmd, ssm);
    break;

  case SCAN_STAGE_SWITCH_TO_FDT_DOWN: {
    guint8 payload[GOODIX55X4_FDT_PAYLOAD_LEN];

    g_print("SWITCH TO FDT DOWN\n");
    if (FPI_DEVICE_GOODIXTLS55X4(dev)->fdt_thresholds_valid) {
      build_fdt_payload(FPI_DEVICE_GOODIXTLS55X4(dev), 0x0c, payload);
      goodix_send_mcu_switch_to_fdt_down(dev, payload, sizeof(payload), NULL,
                                         check_none_cmd, ssm);
    } else {
      goodix_send_mcu_switch_to_fdt_down(
          dev, (guint8 *)fdt_switch_state_down_55X4,
          sizeof(fdt_switch_state_down_55X4), NULL, check_none_cmd, ssm);
    }
    break;
  }
  case SCAN_STAGE_GET_IMG:
    g_print("SWITCH TO GET IMAGE\n");
    // Finger status is reported once a frame has passed the host-side touch
    // check in scan_on_read_img(), not here: an FDT reply alone is not proof
    // that anything is on the plate.
    scan_get_img(dev, ssm);
    break;
  case SCAN_STAGE_SWITCH_TO_FDT_MODE2:
    g_print("SWITCH TO FDT MODE 2\n");
    goodix_send_mcu_switch_to_fdt_mode(
        dev, (guint8 *)fdt_switch_state_mode2_55X4,
        sizeof(fdt_switch_state_mode2_55X4), NULL, check_none_cmd, ssm);
    break;
  case SCAN_STAGE_SWITCH_TO_FDT_UP_NO_REPLY: {
    guint8 payload[GOODIX55X4_FDT_PAYLOAD_LEN];

    g_print("SWITCH TO FDT UP NO REPLY\n");
    if (FPI_DEVICE_GOODIXTLS55X4(dev)->fdt_thresholds_valid) {
      build_fdt_payload(FPI_DEVICE_GOODIXTLS55X4(dev), 0x0e, payload);
      goodix_send_mcu_switch_to_fdt_up_no_reply(dev, payload, sizeof(payload),
                                                NULL, check_none_cmd, ssm);
    } else {
      goodix_send_mcu_switch_to_fdt_up_no_reply(
          dev, (guint8 *)fdt_switch_state_up_55X4,
          sizeof(fdt_switch_state_up_55X4), NULL, check_none_cmd, ssm);
    }
    break;
  }
  case SCAN_STAGE_SWITCH_TO_FDT_UP: {
    guint8 payload[GOODIX55X4_FDT_PAYLOAD_LEN];

    g_print("SWITCH TO FDT UP\n");
    if (FPI_DEVICE_GOODIXTLS55X4(dev)->fdt_thresholds_valid) {
      build_fdt_payload(FPI_DEVICE_GOODIXTLS55X4(dev), 0x0e, payload);
      goodix_send_mcu_switch_to_fdt_up(dev, payload, sizeof(payload), NULL,
                                       check_none_cmd, ssm);
    } else {
      goodix_send_mcu_switch_to_fdt_up(dev,
                                       (guint8 *)fdt_switch_state_up_55X4,
                                       sizeof(fdt_switch_state_up_55X4), NULL,
                                       check_none_cmd, ssm);
    }
    break;
  }
  case SCAN_STAGE_SWITCH_TO_FDT_DONE:
    fpi_ssm_mark_completed(ssm);
    fpi_image_device_report_finger_status(img_dev, FALSE);
    break;
  }
}

static void sleep_run_state(FpiSsm *ssm, FpDevice *dev) {
  FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);

  switch (fpi_ssm_get_cur_state(ssm)) {
  case SLEEP_STAGE_SWITCH_TO_SLEEP_MODE:
    goodix_reset_state(dev);
    g_print("SWITCH TO SLEEP MODE\n");
    goodix_send_mcu_switch_to_sleep_mode(dev, 20, check_idle, ssm);

    break;
  case SLEEP_STAGE_SWITCH_TO_SLEEP_MODE_REALTEK:
    g_print("SWITCH TO SLEEP MODE REALTEK\n");
    goodix_send_mcu_switch_to_sleep_mode_realtek(dev, 0x6c, check_sleep_realtek, ssm);
    break;
  case SLEEP_STAGE_DEACTIVATE:
    g_print("Deactivated\n");
    goodix_reset_state(dev);
//    goodix_cancel_receive(dev);
    GError *error = NULL;
    goodix_shutdown_tls(dev, &error);
    goodix55X4_reset_state(FPI_DEVICE_GOODIXTLS55X4(img_dev));
    fpi_image_device_deactivate_complete(img_dev, error);
    break;
  }  
}

static void write_sensor_complete(FpDevice *dev, gpointer user_data,
                                  GError *error) {
  if (error) {
    fp_err("failed to scan: %s (code: %d)", error->message, error->code);
    return;
  }
  scan_get_img(dev, user_data);
}

static void deactivate_idle_complete(FpDevice *dev, gpointer user_data,
                                     GError *error);

static void scan_complete(FpiSsm *ssm, FpDevice *dev, GError *error) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  self->scan_ssm = NULL;
  cancel_touch_poll(self);
  if (error) {
    g_slist_free_full(self->frames, g_free);
    self->frames = g_slist_alloc();
    if (self->deactivating) {
      if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
          fpi_device_action_is_cancelled(dev))
        g_error_free(error); // dev_deactivate continues the explicit cancel path.
      else
        deactivate_idle_complete(dev, NULL, error);
      return;
    }
    fp_err("failed to scan: %s (code: %d)", error->message, error->code);
    // The warm session is the prime suspect for a scan failure: the sensor
    // re-enumerates onto a new USB address after idle and leaves this one bound
    // to a dead fd. Drop the warm state so the next activate goes cold and
    // re-handshakes. Without this the driver loops instant failures forever,
    // which is exactly why the original warm-session change was reverted.
    self->active = FALSE;
    self->empty_img_valid = FALSE;
    fpi_image_device_session_error(FP_IMAGE_DEVICE(dev), error);
    return;
  }
  if (self->deactivating)
    deactivate_idle_complete(dev, NULL, NULL);
  g_print("finished scan!");
  fp_dbg("finished scan");
}

static void sleep_complete(FpiSsm *ssm, FpDevice *dev, GError *error) {
  if (error) {
    fp_err("failed to sleep: %s (code: %d)", error->message, error->code);
    return;
  }
  g_print("finished sleep!");
  fp_dbg("finished sleep");
}

static void scan_start(FpiDeviceGoodixTls55X4 *dev) {
  g_assert(dev->scan_ssm == NULL);
  dev->touch_poll_attempts = 0;
  dev->scan_ssm = fpi_ssm_new(FP_DEVICE(dev), scan_run_state, SCAN_STAGE_NUM);
  fpi_ssm_start(dev->scan_ssm, scan_complete);
}

// Retained deliberately: dev_deactivate no longer sleeps the MCU (it keeps the
// device warm instead), but this is the teardown to restore if that is ever
// reverted. The real teardown now happens on close, in dev_deinit.
G_GNUC_UNUSED static void sleep_start(FpDevice *dev, gpointer user_data) {
  fpi_ssm_start(fpi_ssm_new(dev, sleep_run_state, SLEEP_STAGE_NUM),
                sleep_complete);
}

// ---- SCAN SECTION END ----

// ---- DEV SECTION START ----

static void dev_init(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  GError *error = NULL;

  // Freshly opened device: not warm, so force a cold activate + handshake.
  FPI_DEVICE_GOODIXTLS55X4(dev)->active = FALSE;
  FPI_DEVICE_GOODIXTLS55X4(dev)->empty_img_valid = FALSE;

  goodix_dev_init(dev, &error);
  fpi_image_device_open_complete(img_dev, error);
}

static void dev_deinit(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  GError *error = NULL;

  // Closing tears down the TLS session (goodix_shutdown_tls), so the next open
  // must re-handshake.
  FPI_DEVICE_GOODIXTLS55X4(dev)->active = FALSE;
  FPI_DEVICE_GOODIXTLS55X4(dev)->empty_img_valid = FALSE;

  goodix_dev_deinit(dev, &error);
  fpi_image_device_close_complete(img_dev, error);
}

static void dev_activate(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  if (self->active) {
    // Warm path: device still enabled and configured, TLS session live from
    // the previous verify. Skipping the activate sequence and the handshake is
    // the whole point -- this is the ~3s per retry. A stale session is caught
    // by scan_complete, which clears the flag so the next activate is cold.
    fp_dbg("device still warm, skipping activate + TLS handshake");
    fpi_image_device_activate_complete(img_dev, NULL);
    return;
  }

  // Cold path: recapture the background on the first scan of this activation.
  self->empty_img_valid = FALSE;
  // Re-read the sensor's own finger-detect thresholds on every cold activation:
  // they are per-unit, and a reply taken while a finger was resting on the
  // plate would otherwise stick for the whole session.
  self->fdt_thresholds_valid = FALSE;
  self->psk_write_attempts = 0;
  GError *error = NULL;
  goodix_shutdown_tls(dev, &error);
  if (error) {
    fpi_image_device_activate_complete(img_dev, error);
    return;
  }

  fpi_ssm_start(fpi_ssm_new(dev, activate_run_state, ACTIVATE_NUM_STATES),
                activate_complete);
}

static void dev_change_state(FpImageDevice *img_dev,
                             FpiImageDeviceState state) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(img_dev);
  G_DEBUG_HERE();

  switch (state) { 
    case FPI_IMAGE_DEVICE_STATE_AWAIT_FINGER_ON: {
      scan_start(self);
      break;
    }
  }
}


static void deactivate_idle_complete(FpDevice *dev, gpointer user_data,
                                     GError *error) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (error) {
    self->active = FALSE;
    self->empty_img_valid = FALSE;
  }
  self->deactivating = FALSE;
  fpi_image_device_deactivate_complete(FP_IMAGE_DEVICE(dev), error);
}

static void dev_deactivate(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  // While the scan is parked on the touch-poll timer no USB command is in
  // flight, so goodix_receive_done() below would drop the cancel on the floor
  // and leave self->scan_ssm running forever (next scan_start() asserts on it,
  // and the warm path would wait for a scan_complete() that never comes).
  // Finish the scan machine ourselves in that case.
  gboolean parked_on_touch_poll = self->touch_poll_source != NULL;
  self->deactivating = TRUE;
  cancel_touch_poll(self);
  if (parked_on_touch_poll && self->scan_ssm) {
    if (self->active && !fpi_device_action_is_cancelled(dev)) {
      fpi_ssm_mark_completed(self->scan_ssm);
      return;
    }
    fpi_ssm_mark_failed(
        self->scan_ssm,
        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Scan cancelled"));
    if (!fpi_device_action_is_cancelled(dev))
      return;
  }
  // The last enrollment image can finish processing before FDT_MODE2 / FDT_UP.
  // Let that scan drain its replies before completing a normal deactivation.
  if (self->active && !fpi_device_action_is_cancelled(dev)) {
    if (!self->scan_ssm)
      deactivate_idle_complete(dev, NULL, NULL);
    return;
  }
  if (self->scan_ssm) {
    goodix_receive_done(dev, NULL, 0,
        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Scan cancelled"));
  }
  // Stop finger detection, while retaining TLS for the next verify attempt.
  goodix_send_mcu_switch_to_idle_mode(dev, 20, deactivate_idle_complete, NULL);
}

// ---- DEV SECTION END ----

static void fpi_device_goodixtls55x4_init(FpiDeviceGoodixTls55X4 *self) {
  self->frames = g_slist_alloc();
}

static void
fpi_device_goodixtls55x4_class_init(FpiDeviceGoodixTls55X4Class *class) {
  FpiDeviceGoodixTlsClass *gx_class = FPI_DEVICE_GOODIXTLS_CLASS(class);
  FpDeviceClass *dev_class = FP_DEVICE_CLASS(class);
  FpImageDeviceClass *img_dev_class = FP_IMAGE_DEVICE_CLASS(class);

  gx_class->interface = GOODIX_55X4_INTERFACE;
  gx_class->ep_in = GOODIX_55X4_EP_IN;
  gx_class->ep_out = GOODIX_55X4_EP_OUT;

  dev_class->id = "goodixtls55x4";
  dev_class->full_name = "Goodix TLS Fingerprint Sensor 55X4";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  dev_class->nr_enroll_stages = 24;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;

  // TODO
  img_dev_class->bz3_threshold = 48;
  img_dev_class->algorithm = FPI_DEVICE_ALGO_SIGFM;
  img_dev_class->img_width = GOODIX55X4_WIDTH;
  img_dev_class->img_height = GOODIX55X4_HEIGHT;

  img_dev_class->img_open = dev_init;
  img_dev_class->img_close = dev_deinit;
  img_dev_class->activate = dev_activate;
  img_dev_class->change_state = dev_change_state;
  img_dev_class->deactivate = dev_deactivate;

  fpi_device_class_auto_initialize_features(dev_class);
}
