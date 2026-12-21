// Unit tests for the per-sensor FDT thresholds and the host-side touch check.
// Mirrors test-goodix-deactivate.c: driver included directly, no USB involved.
#include "../libfprint/drivers/goodixtls/goodix55x4.c"

// Bases reported by one 55x4 unit's FDT_MODE reply (LE uint16 per zone).
static const guint16 sample_bases[GOODIX55X4_FDT_ZONES] = {
    0x016a, 0x019a, 0x018c, 0x017e, 0x0171, 0x019d,
    0x0195, 0x0180, 0x0176, 0x0194, 0x018d, 0x0179,
};

static guint8 *make_fdt_reply(const guint16 bases[GOODIX55X4_FDT_ZONES]) {
  guint8 *reply = g_malloc0(GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);

  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i) {
    reply[GOODIX55X4_FDT_REPLY_HDR + i * 2] = bases[i] & 0xff;
    reply[GOODIX55X4_FDT_REPLY_HDR + i * 2 + 1] = bases[i] >> 8;
  }
  return reply;
}

static FpiDeviceGoodixTls55X4 *new_device(void) {
  FpiDeviceGoodixTls55X4 *self =
      g_object_new(fpi_device_goodixtls55x4_get_type(), NULL);
  g_free(self->frames);
  self->frames = g_slist_alloc();
  return self;
}

// A reply carrying the sensor's measured bases must yield base >> 1 per zone,
// and those thresholds must land in the down/up payloads the sensor receives.
static void learns_per_zone_thresholds(void) {
  g_autoptr(FpiDeviceGoodixTls55X4) self = new_device();
  g_autofree guint8 *reply = make_fdt_reply(sample_bases);
  guint8 payload[GOODIX55X4_FDT_PAYLOAD_LEN];

  g_assert_false(self->fdt_thresholds_valid);
  learn_fdt_thresholds(self, reply, GOODIX55X4_FDT_REPLY_HDR +
                                       GOODIX55X4_FDT_ZONES * 2);
  g_assert_true(self->fdt_thresholds_valid);

  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i)
    g_assert_cmpuint(self->fdt_thresholds[i], ==, sample_bases[i] >> 1);

  build_fdt_payload(self, 0x0c, payload);
  g_assert_cmpuint(payload[0], ==, 0x0c);
  g_assert_cmpuint(payload[1], ==, 0x01);
  g_assert_cmpuint(sizeof(payload), ==, 26);
  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i) {
    g_assert_cmpuint(payload[2 + i * 2], ==, 0x80);
    g_assert_cmpuint(payload[3 + i * 2], ==, sample_bases[i] >> 1);
  }

  // The learned table must not keep the stale per-zone values of the built-in
  // table (which sat ~10x low on such a unit).
  g_assert_cmpuint(self->fdt_thresholds[0], !=, fdt_switch_state_down_55X4[3]);
}

// Truncated replies, and replies with an implausible base, must leave the
// built-in tables in place rather than arming the sensor with a zero threshold.
static void rejects_unusable_replies(void) {
  g_autoptr(FpiDeviceGoodixTls55X4) self = new_device();
  g_autofree guint8 *short_reply = g_malloc0(8);
  guint16 bad_bases[GOODIX55X4_FDT_ZONES];
  g_autofree guint8 *bad_reply;

  learn_fdt_thresholds(self, short_reply, 8);
  g_assert_false(self->fdt_thresholds_valid);
  learn_fdt_thresholds(self, NULL, 0);
  g_assert_false(self->fdt_thresholds_valid);

  memcpy(bad_bases, sample_bases, sizeof(bad_bases));
  bad_bases[5] = 0x0010; // far below any real measurement
  bad_reply = make_fdt_reply(bad_bases);
  learn_fdt_thresholds(self, bad_reply,
                       GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);
  g_assert_false(self->fdt_thresholds_valid);
}

// A reply whose zones span implausible ratios is not a measurement table;
// learning can also be switched off outright for diagnostics.
static void rejects_inconsistent_replies(void) {
  g_autoptr(FpiDeviceGoodixTls55X4) self = new_device();
  guint16 odd_bases[GOODIX55X4_FDT_ZONES];
  g_autofree guint8 *reply;
  g_autofree guint8 *good = make_fdt_reply(sample_bases);

  memcpy(odd_bases, sample_bases, sizeof(odd_bases));
  odd_bases[3] = 0x0e00; // one zone far above the rest
  reply = make_fdt_reply(odd_bases);
  learn_fdt_thresholds(self, reply,
                       GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);
  g_assert_false(self->fdt_thresholds_valid);

  g_setenv("GOODIX55X4_FDT_LEARN", "0", TRUE);
  learn_fdt_thresholds(self, good,
                       GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);
  g_assert_false(self->fdt_thresholds_valid);
  g_unsetenv("GOODIX55X4_FDT_LEARN");
}

// Bases beyond the 8-bit threshold field must saturate, not wrap.
static void saturates_wide_bases(void) {
  g_autoptr(FpiDeviceGoodixTls55X4) self = new_device();
  guint16 wide_bases[GOODIX55X4_FDT_ZONES];
  g_autofree guint8 *reply;

  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i)
    wide_bases[i] = 0x0300 + i;
  reply = make_fdt_reply(wide_bases);
  learn_fdt_thresholds(self, reply,
                       GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);
  g_assert_true(self->fdt_thresholds_valid);
  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i)
    g_assert_cmpuint(self->fdt_thresholds[i], ==, 0xff);
}

// Thresholds are learned once: a reply taken while a finger rests on the plate
// must not overwrite the clean measurement of the same activation.
static void learns_only_once(void) {
  g_autoptr(FpiDeviceGoodixTls55X4) self = new_device();
  g_autofree guint8 *first = make_fdt_reply(sample_bases);
  guint16 loaded_bases[GOODIX55X4_FDT_ZONES];
  g_autofree guint8 *loaded;

  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i)
    loaded_bases[i] = sample_bases[i] * 3;
  loaded = make_fdt_reply(loaded_bases);

  learn_fdt_thresholds(self, first,
                       GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);
  learn_fdt_thresholds(self, loaded,
                       GOODIX55X4_FDT_REPLY_HDR + GOODIX55X4_FDT_ZONES * 2);
  for (int i = 0; i != GOODIX55X4_FDT_ZONES; ++i)
    g_assert_cmpuint(self->fdt_thresholds[i], ==, sample_bases[i] >> 1);
}

// The host-side check separates an idle plate from a real contact.
static void diff_score_separates_touch_from_idle(void) {
  Goodix55X4Pix *background = g_new0(Goodix55X4Pix, GOODIX55X4_FRAME_SIZE);
  Goodix55X4Pix *frame = g_new0(Goodix55X4Pix, GOODIX55X4_FRAME_SIZE);

  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    background[i] = 1000;
    frame[i] = 1000;
  }
  g_assert_cmpfloat(frame_diff_score(frame, background), ==, 0.0);
  // Idle-plate noise stays far below the threshold.
  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i)
    frame[i] = background[i] + (i % 2 ? 4 : -4);
  g_assert_cmpfloat(frame_diff_score(frame, background), <,
                    GOODIX55X4_TOUCH_DIFF_DEFAULT);
  // A real contact sits far above it.
  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i)
    frame[i] = background[i] / 2;
  g_assert_cmpfloat(frame_diff_score(frame, background), >,
                    GOODIX55X4_TOUCH_DIFF_DEFAULT);

  g_free(frame);
  g_free(background);
}

// The threshold can be overridden at runtime; garbage is ignored.
static void touch_threshold_override(void) {
  g_assert_cmpfloat(touch_diff_threshold(), ==, GOODIX55X4_TOUCH_DIFF_DEFAULT);
  g_setenv("GOODIX55X4_TOUCH_DIFF", "200", TRUE);
  g_assert_cmpfloat(touch_diff_threshold(), ==, 200.0);
  g_setenv("GOODIX55X4_TOUCH_DIFF", "not-a-number", TRUE);
  g_assert_cmpfloat(touch_diff_threshold(), ==, GOODIX55X4_TOUCH_DIFF_DEFAULT);
  g_setenv("GOODIX55X4_TOUCH_DIFF", "0", TRUE);
  g_assert_cmpfloat(touch_diff_threshold(), ==, GOODIX55X4_TOUCH_DIFF_DEFAULT);
  g_unsetenv("GOODIX55X4_TOUCH_DIFF");
}

int main(int argc, char **argv) {
  g_test_init(&argc, &argv, NULL);
  // The driver warns when it falls back to the built-in threshold tables;
  // those paths are exactly what two of these tests exercise.
  g_log_set_always_fatal(G_LOG_FATAL_MASK);
  g_test_add_func("/goodix-fdt/learns-per-zone-thresholds",
                  learns_per_zone_thresholds);
  g_test_add_func("/goodix-fdt/rejects-unusable-replies",
                  rejects_unusable_replies);
  g_test_add_func("/goodix-fdt/saturates-wide-bases", saturates_wide_bases);
  g_test_add_func("/goodix-fdt/rejects-inconsistent-replies",
                  rejects_inconsistent_replies);
  g_test_add_func("/goodix-fdt/learns-only-once", learns_only_once);
  g_test_add_func("/goodix-fdt/diff-score", diff_score_separates_touch_from_idle);
  g_test_add_func("/goodix-fdt/touch-threshold-override",
                  touch_threshold_override);
  return g_test_run();
}
