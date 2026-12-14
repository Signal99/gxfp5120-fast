/*
 * Goodix GXFP5120 behind an ITE EC (ACPI GXFP5120, spidev + GPIO data-ready).
 *
 * g5120_transport.c is the hardened userspace tool ported into the driver: it
 * opens the spidev node libfprint discovered through udev, runs the per-press
 * sequence (0xd0 TLS-PSK handshake -> 0xd4 -> 0x32 arm -> FDT event -> 0x20 ->
 * 0xc0 plaintext frame) with the drain/retry handling the EC needs, and
 * returns a 64x80 frame. g5120_match.c is the dense alignment/NCC matcher that
 * was validated against the Python prototype (same finger ~0.90, impostors
 * <= 0.17).
 *
 * The EC replays its output buffer, so every command in the transport gets one
 * drain+retry; a capture takes a few seconds.
 */
#include "drivers_api.h"
#include "fpi-device.h"
#include "fpi-print.h"
#include "gxfp5120.h"

#include <gio/gio.h>
#include <stdlib.h>
#include <string.h>

#include "g5120_transport.h"
#include "g5120_image.h"
#include "g5120_match.h"

#define GXFP5120_ENROLL_STAGES 3
/* NCC * 100. Same-finger frames measured 0.90-0.92, impostors <= 0.17. */
#define GXFP5120_MATCH_THRESHOLD 70
/* A new enrolment view must at least loosely agree with the earlier ones. */
#define GXFP5120_STAGE_MIN_NCC 25
/* A verify score in [AMBIGUOUS_MIN, MATCH_THRESHOLD) gets one automatic
 * re-scan (fprintd restarts verify on retry errors). Below AMBIGUOUS_MIN the
 * scan is a clear mismatch and is rejected without a second chance. */
#define GXFP5120_AMBIGUOUS_MIN 60
#define GXFP5120_DEFAULT_PSK "/etc/gxfp5120/psk.bin"
#define GXFP5120_DEFAULT_GPIOCHIP "/dev/gpiochip0"
#define GXFP5120_DEFAULT_IRQ_LINE 279

struct _FpiDeviceGxfp5120
{
  FpDevice parent;

  gboolean  opened;
  GMutex    lock;
  GCond     cond;
  gboolean  capturing;   /* a capture worker is running */

  GPtrArray *views;  /* GBytes with G5120_T_PIX bytes, current enrolment */
  FpPrint   *print;  /* current enrolment print */
  int        stage_attempts;
  int        capture_failures;
  gboolean   verify_ambiguous;   /* one re-scan already requested */
  int        verify_keepalive;   /* 剩余 keepalive 重试次数（锁屏/登录首触防取消） */
  int        keepalive_retries;  /* 配置：初始 keepalive 次数 */
  int        keepalive_ms;       /* 配置：单次 keepalive 窗口 */
  int        touch_timeout;      /* 配置：长等待秒数 */
  int        fail_retries;       /* 配置：失败自动重试次数（0=关闭，保持三次机会逻辑） */
  int        fail_retries_left;  /* 剩余失败重试次数 */
};

G_DEFINE_TYPE (FpiDeviceGxfp5120, fpi_device_gxfp5120, FP_TYPE_DEVICE)

/* GBytes unref has a typed signature; GLib callbacks want GDestroyNotify. */
static void
bytes_unref_void (gpointer data)
{
  g_bytes_unref (data);
}

static const char *
psk_path (void)
{
  const char *p = g_getenv ("GXFP5120_PSK");

  return p && *p ? p : GXFP5120_DEFAULT_PSK;
}

/* ---- template and scoring ------------------------------------------------ */

static GVariant *
views_to_variant (GPtrArray *views)
{
  GVariantBuilder b;

  g_variant_builder_init (&b, G_VARIANT_TYPE ("aay"));
  for (guint i = 0; i < views->len; i++)
    {
      GBytes *bytes = g_ptr_array_index (views, i);
      gsize len;
      const guint8 *data = g_bytes_get_data (bytes, &len);

      g_variant_builder_add_value (&b,
                                   g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                              data, len, 1));
    }
  return g_variant_builder_end (&b);
}

static GPtrArray *
variant_to_views (GVariant *variant)
{
  g_autoptr(GPtrArray) views = g_ptr_array_new_with_free_func (bytes_unref_void);
  GVariantIter iter;
  GVariant *child;

  if (variant == NULL)
    return NULL;
  g_variant_iter_init (&iter, variant);
  while ((child = g_variant_iter_next_value (&iter)) != NULL)
    {
      gsize len = 0;
      gconstpointer data = g_variant_get_fixed_array (child, &len, 1);

      if (len == G5120_T_PIX)
        g_ptr_array_add (views, g_bytes_new (data, len));
      g_variant_unref (child);
    }
  if (views->len == 0)
    return NULL;
  return g_steal_pointer (&views);
}

static int
score_pair (GBytes *a, GBytes *b)
{
  G5120Image ia = { .width = G5120_T_W, .height = G5120_T_H };
  G5120Image ib = { .width = G5120_T_W, .height = G5120_T_H };
  gsize la, lb;
  const guint8 *pa = g_bytes_get_data (a, &la);
  const guint8 *pb = g_bytes_get_data (b, &lb);
  G5120Match m;

  if (la != G5120_T_PIX || lb != G5120_T_PIX)
    return -1;
  memcpy (ia.pix, pa, G5120_T_PIX);
  memcpy (ib.pix, pb, G5120_T_PIX);
  m = g5120_match (&ia, &ib);
  return m.ncc < 0 ? -1 : (int) (m.ncc * 100);
}

static int
score_probe_views (GBytes *probe, GPtrArray *views)
{
  int best = -1;

  for (guint i = 0; views && i < views->len; i++)
    {
      int s = score_pair (probe, g_ptr_array_index (views, i));

      if (s > best)
        best = s;
    }
  return best;
}

static int
score_probe_print (GBytes *probe, FpPrint *print)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GPtrArray) views = NULL;

  g_object_get (print, "fpi-data", &data, NULL);
  if (data == NULL)
    return -1;
  views = variant_to_views (data);
  return score_probe_views (probe, views);
}

typedef struct { GBytes *a; GBytes *b; } CapturedFrames;
static void frames_free (gpointer p) {
  CapturedFrames *f = p;
  if (f == NULL) return;
  g_clear_pointer (&f->a, g_bytes_unref);
  g_clear_pointer (&f->b, g_bytes_unref);
  g_free (f);
}
typedef struct { FpiDeviceGxfp5120 *self; gboolean dual; gboolean verify; } CaptureJob;
static void capture_job_free (gpointer p) { g_free (p); }
G_DEFINE_AUTOPTR_CLEANUP_FUNC (CapturedFrames, frames_free)

/* ---- capture worker ------------------------------------------------------ */

static void
capture_thread (GTask        *task,
                gpointer      source,
                gpointer      task_data,
                GCancellable *cancellable)
{
  CaptureJob *job = task_data;
  FpiDeviceGxfp5120 *self = job->self;
  g_autofree guint8 *pix_a = g_malloc0 (G5120_T_PIX);
  g_autofree guint8 *pix_b = job->dual ? g_malloc0 (G5120_T_PIX) : NULL;
  int rc;

  if (g_task_return_error_if_cancelled (task))
    goto out;

  /* 单帧路径也直接调用 capture_dual，保留 -5（keepalive retry）等返回码；
   * 旧写法经 g5120_lib_capture 包装会把 -5 变成 -1，导致 identify 无法 retry。 */
  rc = g5120_lib_capture_dual (psk_path (), pix_a, job->dual ? pix_b : NULL);
  if (rc == -5 && job->verify)
    g_task_return_new_error (task, FP_DEVICE_RETRY, FP_DEVICE_RETRY_GENERAL,
                             "no touch within keepalive window");
  else if (rc <= 0)
    g_task_return_new_error (task, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                             "capture failed (transport rc=%d)", rc);
  else
    {
      CapturedFrames *frames = g_new0 (CapturedFrames, 1);
      frames->a = g_bytes_new (pix_a, G5120_T_PIX);
      if (rc > 1 && pix_b != NULL)
        frames->b = g_bytes_new (pix_b, G5120_T_PIX);
      g_task_return_pointer (task, frames, frames_free);
    }

out:
  g_mutex_lock (&self->lock);
  self->capturing = FALSE;
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
}

static void
start_capture (FpDevice *device, gboolean dual, gboolean verify, GAsyncReadyCallback callback, gpointer user_data)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  GTask *task;
  CaptureJob *job;

  g_mutex_lock (&self->lock);
  self->capturing = TRUE;
  g_mutex_unlock (&self->lock);

  job = g_new0 (CaptureJob, 1);
  job->self = self;
  job->dual = dual;
  job->verify = verify;
  task = g_task_new (device, fpi_device_get_cancellable (device), callback, user_data);
  g_task_set_task_data (task, job, capture_job_free);
  g_task_run_in_thread (task, capture_thread);
  g_object_unref (task);
}

static void
dev_cancel (FpDevice *device)
{
  /* The blocking transport polls lib_cancelled in its read loops, so the
   * worker returns within ~100 ms; close waits for it below. */
  g5120_lib_cancel ();
}

/* ---- open / close / probe ------------------------------------------------ */

static void
dev_suspend (FpDevice *device)
{
  /* 取消正在进行的采集；libfprint 会据此取消当前动作。设备状态在 resume 时重建。 */
  g5120_lib_cancel ();
  fpi_device_suspend_complete (device,
                               fpi_device_error_new_msg (FP_DEVICE_ERROR_NOT_SUPPORTED,
                                                         "suspend cancels the current action; session is re-initialised on resume"));
}

static void
dev_resume (FpDevice *device)
{
  g5120_lib_session_invalidate ();

  fpi_device_resume_complete (device, NULL);
}

static void
dev_probe (FpDevice *device)
{
  fpi_device_probe_complete (device, "gxfp5120",
                             "Goodix GXFP5120 (ITE EC, SPI)", NULL);
}

static void
dev_open (FpDevice *device)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  const gchar *spidev = fpi_device_get_udev_data (device, FPI_DEVICE_UDEV_SUBTYPE_SPIDEV);
  const gchar *chip = g_getenv ("GXFP5120_GPIOCHIP");
  const gchar *line_env = g_getenv ("GXFP5120_IRQ_LINE");
  int line = line_env && *line_env ? atoi (line_env) : GXFP5120_DEFAULT_IRQ_LINE;
  int rc;

  if (spidev == NULL)
    {
      fpi_device_open_complete (device,
                                fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                          "no spidev node from udev"));
      return;
    }
  if (chip == NULL || *chip == '\0')
    chip = GXFP5120_DEFAULT_GPIOCHIP;

  self->verify_ambiguous = FALSE;
  {
    const char *v;
    int n;
    self->keepalive_retries = 8;
    self->keepalive_ms = 800;
    self->touch_timeout = 300;
    self->fail_retries = 0;
    v = g_getenv ("GXFP5120_FAIL_RETRIES");
    if (v && *v) { n = (int) g_ascii_strtoll (v, NULL, 10); if (n >= 0) self->fail_retries = n; }
    v = g_getenv ("GXFP5120_KEEPALIVE_RETRIES");
    if (v && *v) { n = (int) g_ascii_strtoll (v, NULL, 10); if (n >= 0) self->keepalive_retries = n; }
    v = g_getenv ("GXFP5120_KEEPALIVE_MS");
    if (v && *v) { n = (int) g_ascii_strtoll (v, NULL, 10); if (n > 0) self->keepalive_ms = n; }
    v = g_getenv ("GXFP5120_TOUCH_TIMEOUT");
    if (v && *v) { n = (int) g_ascii_strtoll (v, NULL, 10); if (n > 0) self->touch_timeout = n; }
    self->verify_keepalive = self->keepalive_retries;
    self->fail_retries_left = self->fail_retries;
    g5120_lib_set_touch_timeout (self->touch_timeout);
  }
  g5120_lib_set_keepalive (0);
  g_mutex_lock (&self->lock);
  rc = g5120_lib_open (spidev, chip, line);
  self->opened = (rc == 0);
  g_mutex_unlock (&self->lock);

  if (rc != 0)
    {
      fpi_device_open_complete (device,
                                fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                          "cannot open %s (gpio %s line %d, rc=%d)",
                                                          spidev, chip, line, rc));
      return;
    }
  /* 打开时只做轻量预热（不握手、不发清理命令），避免触发 EC 重放风暴 */
  if (g5120_lib_warm_light () != 0)
    fp_warn ("EC did not answer the state query even after D5 recovery; captures may fail");
  fp_info ("opened %s (gpio %s line %d)", spidev, chip, line);
  fpi_device_open_complete (device, NULL);
}

static void
dev_close (FpDevice *device)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);

  g_mutex_lock (&self->lock);
  if (self->capturing)
    {
      g5120_lib_cancel ();
      while (self->capturing)
        g_cond_wait (&self->cond, &self->lock);
    }
  if (self->opened)
    {
      g5120_lib_close ();
      self->opened = FALSE;
    }
  g_mutex_unlock (&self->lock);
  fpi_device_close_complete (device, NULL);
}

/* ---- enrol --------------------------------------------------------------- */

static void
enroll_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FpDevice *device = FP_DEVICE (source);
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(CapturedFrames) frames = g_task_propagate_pointer (G_TASK (result), &error);

  if (frames == NULL)
    {
      if (self->capture_failures < 2)
        {
          self->capture_failures++;
          fp_warn ("enrol capture failed (%s); retrying (%d/2)",
                   error ? error->message : "unknown", self->capture_failures);
          g_clear_error (&error);
          fpi_device_enroll_progress (device, self->views ? self->views->len : 0, NULL,
                                      fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                                "Could not read the fingerprint; place the finger again"));
          start_capture (device, FALSE, FALSE, enroll_done, self);
          return;
        }
      g_clear_pointer (&self->views, g_ptr_array_unref);
      g_clear_object (&self->print);
      fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
      return;
    }
  self->capture_failures = 0;

  if (self->views->len > 0)
    {
      int best = score_probe_views (frames->a, self->views);

      if (best >= 0 && best < GXFP5120_STAGE_MIN_NCC && self->stage_attempts < 3)
        {
          self->stage_attempts++;
          fp_warn ("enrol view %u rejected: best NCC %d < %d (attempt %d)",
                   self->views->len + 1, best, GXFP5120_STAGE_MIN_NCC,
                   self->stage_attempts);
          fpi_device_enroll_progress (device, self->views->len, NULL,
                                      fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                                "This touch does not match the earlier ones (%d); try again",
                                                                best));
          start_capture (device, FALSE, FALSE, enroll_done, self);
          return;
        }
      self->stage_attempts = 0;
    }

  g_ptr_array_add (self->views, g_bytes_ref (frames->a));
  fpi_device_enroll_progress (device, self->views->len, NULL, NULL);
  fp_dbg ("enrol view %u accepted", self->views->len);

  if (self->views->len < GXFP5120_ENROLL_STAGES)
    {
      start_capture (device, FALSE, FALSE, enroll_done, self);
      return;
    }

  fpi_print_set_type (self->print, FPI_PRINT_RAW);
  g_object_set (self->print, "fpi-data", views_to_variant (self->views), NULL);
  g_clear_pointer (&self->views, g_ptr_array_unref);
  fpi_device_enroll_complete (device, g_object_ref (self->print), NULL);
  g_clear_object (&self->print);
}

static void
dev_enroll (FpDevice *device)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  FpPrint *print = NULL;

  g_clear_pointer (&self->views, g_ptr_array_unref);
  self->views = g_ptr_array_new_with_free_func (bytes_unref_void);
  self->stage_attempts = 0;
  self->capture_failures = 0;

  fpi_device_get_enroll_data (device, &print);
  if (print == NULL)
    {
      fpi_device_enroll_complete (device, NULL,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                            "no print passed to enrol"));
      return;
    }
  g_clear_object (&self->print);
  self->print = g_object_ref (print);

  /* 防 keepalive 全局值从 verify/identify 泄漏：注册不使用 keepalive */
  g5120_lib_set_keepalive (0);
  start_capture (device, FALSE, FALSE, enroll_done, self);
}

/* ---- verify / identify --------------------------------------------------- */

static void
verify_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FpDevice *device = FP_DEVICE (source);
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(CapturedFrames) frames = g_task_propagate_pointer (G_TASK (result), &error);
  FpPrint *print = NULL;
  int best = -1;

  fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);

  if (error != NULL && error->domain == FP_DEVICE_RETRY)
    {
      /* keepalive：让 fprintd 在同一个 VerifyStart 内重启验证 */
      fpi_device_verify_report (device, FPI_MATCH_ERROR, NULL, g_steal_pointer (&error));
      fpi_device_verify_complete (device, NULL);
      return;
    }

  if (frames == NULL)
    {
      self->verify_keepalive = self->keepalive_retries;
      self->fail_retries_left = self->fail_retries;
      self->verify_ambiguous = FALSE;
      g5120_lib_set_keepalive (0);
      fpi_device_verify_complete (device, g_steal_pointer (&error));
      return;
    }

  fpi_device_get_verify_data (device, &print);
  if (print == NULL)
    {
      fpi_device_verify_complete (device,
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                            "no print passed to verify"));
      return;
    }
  best = score_probe_print (frames->a, print);
  if (frames->b != NULL)
    {
      int best_b = score_probe_print (frames->b, print);
      fp_info ("verify: frame b NCC %d (frame a %d)", best_b, best);
      if (best_b > best)
        best = best_b;
    }
  fp_info ("verify: best NCC %d (threshold %d, ambiguous below %d)",
           best, GXFP5120_MATCH_THRESHOLD, GXFP5120_AMBIGUOUS_MIN);

  if (best >= GXFP5120_MATCH_THRESHOLD)
    {
      self->verify_ambiguous = FALSE;
      self->verify_keepalive = self->keepalive_retries;
      self->fail_retries_left = self->fail_retries;
      g5120_lib_set_keepalive (0);
      fpi_device_verify_report (device, FPI_MATCH_SUCCESS, print, NULL);
      fpi_device_verify_complete (device, NULL);
      return;
    }

  if (self->fail_retries_left > 0)
    {
      /* 可配置：首次失败自动重试（默认 0=关闭，保持 Deepin 三次机会逻辑）。
       * 设为 1 时：首次失败上报 retry，fprintd 在同一 VerifyStart 内重启验证。 */
      self->fail_retries_left--;
      fpi_device_verify_report (device, FPI_MATCH_ERROR, NULL,
                                fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                          "Fingerprint score %d did not match; please scan again",
                                                          best));
      fpi_device_verify_complete (device, NULL);
      return;
    }

  if (best >= GXFP5120_AMBIGUOUS_MIN && !self->verify_ambiguous)
    {
      /* Borderline: let fprintd restart the verify once so a second scan can
       * supersede this one (fprintd emits "verify-retry-scan"). */
      self->verify_ambiguous = TRUE;
      fpi_device_verify_report (device, FPI_MATCH_ERROR, NULL,
                                fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                          "Fingerprint score %d is borderline; please scan again",
                                                          best));
      fpi_device_verify_complete (device, NULL);
      return;
    }

  self->verify_ambiguous = FALSE;
  self->verify_keepalive = self->keepalive_retries;
  self->fail_retries_left = self->fail_retries;
  g5120_lib_set_keepalive (0);
  fpi_device_verify_report (device, FPI_MATCH_FAIL, NULL, NULL);
  fpi_device_verify_complete (device, NULL);
}

static void
identify_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FpDevice *device = FP_DEVICE (source);
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  g_autoptr(GError) error = NULL;
  g_autoptr(CapturedFrames) frames = g_task_propagate_pointer (G_TASK (result), &error);
  GPtrArray *prints = NULL;
  FpPrint *match = NULL;
  int best = -1;

  fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);

  if (error != NULL && error->domain == FP_DEVICE_RETRY)
    {
      /* keepalive：让 fprintd 在同一 identify 动作内重启。
       * 注意：不重置 verify_keepalive —— 由 setup_keepalive 递减，用尽后转长等待；
       * 若在此重置，会变成无限 keepalive 重试。 */
      fpi_device_identify_report (device, NULL, NULL, g_steal_pointer (&error));
      fpi_device_identify_complete (device, NULL);
      return;
    }

  if (frames == NULL)
    {
      self->verify_keepalive = self->keepalive_retries;
      self->verify_ambiguous = FALSE;
      g5120_lib_set_keepalive (0);
      fpi_device_identify_complete (device, g_steal_pointer (&error));
      return;
    }
  self->verify_keepalive = self->keepalive_retries;
  self->fail_retries_left = self->fail_retries;

  fpi_device_get_identify_data (device, &prints);
  for (guint i = 0; prints && i < prints->len; i++)
    {
      FpPrint *print = g_ptr_array_index (prints, i);
      int score = score_probe_print (frames->a, print);

      if (frames->b != NULL)
        {
          int score_b = score_probe_print (frames->b, print);
          if (score_b > score)
            score = score_b;
        }
      if (score > best)
        {
          best = score;
          match = print;
        }
    }
  fp_info ("identify: best NCC %d", best);
  /* libfprint requires exactly one report per identify, including "no match". */
  if (best >= GXFP5120_MATCH_THRESHOLD)
    {
      self->verify_ambiguous = FALSE;
      g5120_lib_set_keepalive (0);
      fpi_device_identify_report (device, match, NULL, NULL);
    }
  else if (best >= GXFP5120_AMBIGUOUS_MIN && !self->verify_ambiguous)
    {
      /* 60-69 模糊区：与 verify 一致，让 fprintd 在同一 identify 动作内自动再扫一次 */
      self->verify_ambiguous = TRUE;
      fpi_device_identify_report (device, NULL, NULL,
                                  fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                            "Fingerprint score %d is borderline; please scan again",
                                                            best));
    }
  else
    {
      self->verify_ambiguous = FALSE;
      g5120_lib_set_keepalive (0);
      fpi_device_identify_report (device, NULL, NULL, NULL);
    }
  fpi_device_identify_complete (device, NULL);
}

static void
setup_keepalive (FpDevice *device, FpiDeviceGxfp5120 *self)
{
  const char *ka = g_getenv ("GXFP5120_KEEPALIVE");

  if (ka != NULL && ka[0] == '0')
    g5120_lib_set_keepalive (0);
  else if (self->verify_keepalive > 0)
    {
      /* 验证/识别开始后若长时间未触摸，返回 retry 让 fprintd 在同一动作内
       * 重启，避免客户端在 ~1s 时误判并取消，或长时间挂起。 */
      g5120_lib_set_keepalive (self->keepalive_ms > 0 ? self->keepalive_ms : 800);
      self->verify_keepalive--;
    }
  else
    g5120_lib_set_keepalive (0);

  fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
}

static void
dev_verify (FpDevice *device)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);

  setup_keepalive (device, self);
  start_capture (device, TRUE, TRUE, verify_done, self);
}

static void
dev_identify (FpDevice *device)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (device);
  GPtrArray *prints = NULL;

  /* fprintd runs an identify before enrolment as a duplicate check. With an
   * empty gallery there is nothing to compare against, so skip the capture
   * (and the extra finger press) and report "no match" right away. */
  fpi_device_get_identify_data (device, &prints);
  if (prints == NULL || prints->len == 0)
    {
      fp_dbg ("identify: empty gallery, reporting no match");
      fpi_device_identify_report (device, NULL, NULL, NULL);
      fpi_device_identify_complete (device, NULL);
      return;
    }

  setup_keepalive (device, self);
  start_capture (device, TRUE, TRUE, identify_done, self);
}

/* ---- class --------------------------------------------------------------- */

static const FpIdEntry gxfp5120_id_table[] = {
  { .udev_types = FPI_DEVICE_UDEV_SUBTYPE_SPIDEV,
    .spi_acpi_id = "GXFP5120", .driver_data = 0 },
  { }
};

static void
fpi_device_gxfp5120_finalize (GObject *object)
{
  FpiDeviceGxfp5120 *self = FPI_DEVICE_GXFP5120 (object);

  g_clear_pointer (&self->views, g_ptr_array_unref);
  g_clear_object (&self->print);
  g_cond_clear (&self->cond);
  g_mutex_clear (&self->lock);
  G_OBJECT_CLASS (fpi_device_gxfp5120_parent_class)->finalize (object);
}

static void
fpi_device_gxfp5120_init (FpiDeviceGxfp5120 *self)
{
  g_mutex_init (&self->lock);
  g_cond_init (&self->cond);
}

static void
fpi_device_gxfp5120_class_init (FpiDeviceGxfp5120Class *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  dev_class->id = "gxfp5120";
  dev_class->full_name = "Goodix GXFP5120 behind an ITE EC (TLS-PSK, SPI)";
  dev_class->type = FP_DEVICE_TYPE_UDEV;
  dev_class->id_table = gxfp5120_id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = GXFP5120_ENROLL_STAGES;
  dev_class->temp_hot_seconds = -1;

  dev_class->probe = dev_probe;
  dev_class->open = dev_open;
  dev_class->close = dev_close;
  dev_class->enroll = dev_enroll;
  dev_class->verify = dev_verify;
  dev_class->identify = dev_identify;
  dev_class->cancel = dev_cancel;
  dev_class->suspend = dev_suspend;
  dev_class->resume = dev_resume;

  fpi_device_class_auto_initialize_features (dev_class);

  G_OBJECT_CLASS (klass)->finalize = fpi_device_gxfp5120_finalize;
}
