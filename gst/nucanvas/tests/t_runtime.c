/* T4: cells moved/resized while playing (copy mode), a canvas-mode (decoder) cell refuses to move, on-eos=keep|clear.
 * Board: cd /mnt/vc8k/canvas/nuc; GST_PLUGIN_PATH=$PWD ./t_runtime   (needs ../m_1024x600.avi and libgstnucanvas.so + patched v4l2 plugin there). exit 0 = all pass. */
#include <stdio.h>
#include <string.h>
#include <gst/gst.h>
#include <gst/video/video.h>

static int fails;
#define CHECK(c, ...) do { int ok_ = !!(c); printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); fails += !ok_; } while (0)
#define BGY 55

static GstElement *pipe_, *canvas;
static GstBuffer *last;
static GMainLoop *loop;
static GMutex lock;

static GstPadProbeReturn
probe (GstPad * pad G_GNUC_UNUSED, GstPadProbeInfo * info, gpointer u G_GNUC_UNUSED)
{
  g_mutex_lock (&lock);
  gst_buffer_replace (&last, GST_PAD_PROBE_INFO_BUFFER (info));
  g_mutex_unlock (&lock);
  return GST_PAD_PROBE_OK;
}

/* fraction of Y samples of the rect that equal the background */
static double
bg_fraction (int x, int y, int w, int h)
{
  GstMapInfo m;
  GstBuffer *b;
  long n = 0;
  int r, c;

  g_mutex_lock (&lock);
  b = last ? gst_buffer_ref (last) : NULL;
  g_mutex_unlock (&lock);
  if (!b || !gst_buffer_map (b, &m, GST_MAP_READ))
    return -1;
  for (r = y; r < y + h; r++)
    for (c = x; c < x + w; c++)
      n += m.data[(long) r * 1024 + c] == BGY;
  gst_buffer_unmap (b, &m);
  gst_buffer_unref (b);
  return (double) n / (w * h);
}

static void
set_pad (const char *pad, const char *prop, int v)
{
  GstPad *p = gst_element_get_static_pad (canvas, pad);
  g_object_set (p, prop, v, NULL);
  gst_object_unref (p);
}

static int
get_pad (const char *pad, const char *prop)
{
  GstPad *p = gst_element_get_static_pad (canvas, pad);
  int v;
  g_object_get (p, prop, &v, NULL);
  gst_object_unref (p);
  return v;
}

static int step;

static gboolean
tick (gpointer u G_GNUC_UNUSED)
{
  double f;
  switch (step++) {
    case 0:   /* t=1 */
      CHECK ((f = bg_fraction (0, 0, 256, 144)) < 0.5, "s0 shows a picture at start (bg %.2f)", f);
      CHECK ((f = bg_fraction (256, 0, 256, 144)) < 0.5, "s1 shows a picture at start (bg %.2f)", f);
      CHECK ((f = bg_fraction (512, 0, 512, 300)) < 0.5, "s3 (decoder) shows a picture at start (bg %.2f)", f);
      CHECK ((f = bg_fraction (0, 448, 256, 144)) < 0.5, "s4 (decoder) shows a picture at start (bg %.2f)", f);
      /* move the live copy cell (ypos first, the intermediate cell must not overlap) and then grow it */
      set_pad ("sink_0", "ypos", 304);
      set_pad ("sink_0", "xpos", 512);
      set_pad ("sink_0", "width", 512);
      set_pad ("sink_0", "height", 288);
      /* the decoder cell cannot follow */
      set_pad ("sink_3", "ypos", 4);
      return TRUE;
    case 1:   /* t=2 */
      CHECK (get_pad ("sink_0", "xpos") == 512 && get_pad ("sink_0", "width") == 512, "s0 properties moved/resized");
      CHECK ((f = bg_fraction (0, 0, 256, 144)) > 0.99, "s0 old place cleared (bg %.2f)", f);
      CHECK ((f = bg_fraction (512, 304, 512, 288)) < 0.5, "s0 new place shows the picture, whole new size (bg %.2f)", f);
      CHECK (get_pad ("sink_3", "ypos") == 0, "decoder cell move refused (ypos %d)", get_pad ("sink_3", "ypos"));
      CHECK ((f = bg_fraction (512, 0, 512, 300)) < 0.5, "decoder cell still shows its picture (bg %.2f)", f);
      return TRUE;
    case 2:   /* t=4: the 2 s copy streams are over */
      CHECK ((f = bg_fraction (256, 0, 256, 144)) > 0.99, "s1 on-eos=clear: cell is background (bg %.2f)", f);
      CHECK ((f = bg_fraction (0, 160, 256, 144)) < 0.5, "s2 on-eos=keep: last picture stays (bg %.2f)", f);
      return TRUE;
    case 3:   /* t=7: the decoder streams are over */
      CHECK ((f = bg_fraction (512, 0, 512, 300)) < 0.5, "decoder, on-eos=keep: last picture stays (bg %.2f)", f);
      CHECK ((f = bg_fraction (0, 448, 256, 144)) > 0.99, "decoder, on-eos=clear: cell is background (bg %.2f)", f);
      CHECK ((f = bg_fraction (512, 304, 512, 288)) < 0.5, "live cell still running (bg %.2f)", f);
      g_main_loop_quit (loop);
      return FALSE;
  }
  return FALSE;
}

int
main (int argc, char **argv)
{
  GError *err = NULL;
  GstPad *src;
  const char *V = "filesrc location=../m_1024x600.avi ! avidemux ! jpegparse ! v4l2jpegdec";
  gchar *d;

  gst_init (&argc, &argv);
  d = g_strdup_printf ("nucanvas name=c width=1024 height=608 bg=0x203040 memory=dumb "
      "sink_0::xpos=0 sink_0::ypos=0 sink_0::width=256 sink_0::height=144 "
      "sink_1::xpos=256 sink_1::ypos=0 sink_1::width=256 sink_1::height=144 sink_1::on-eos=clear "
      "sink_2::xpos=0 sink_2::ypos=160 sink_2::width=256 sink_2::height=144 "
      "sink_3::xpos=512 sink_3::ypos=0 sink_3::width=512 sink_3::height=300 "
      "sink_4::xpos=0 sink_4::ypos=448 sink_4::width=256 sink_4::height=144 sink_4::on-eos=clear "
      "c. ! fakesink sync=true "
      "videotestsrc is-live=true pattern=smpte ! video/x-raw,format=NV12,width=256,height=144,framerate=30/1 ! c.sink_0 "
      "videotestsrc is-live=true num-buffers=60 pattern=ball ! video/x-raw,format=NV12,width=256,height=144,framerate=30/1 ! c.sink_1 "
      "videotestsrc is-live=true num-buffers=60 pattern=smpte ! video/x-raw,format=NV12,width=256,height=144,framerate=30/1 ! c.sink_2 "
      "%s ! c.sink_3 %s ! c.sink_4", V, V);
  pipe_ = gst_parse_launch (d, &err);
  canvas = pipe_ ? gst_bin_get_by_name (GST_BIN (pipe_), "c") : NULL;
  if (!canvas) {
    printf ("FAIL parse: %s (GST_PLUGIN_PATH must contain libgstnucanvas.so and the patched v4l2 plugin)\n",
        err ? err->message : "?");
    return 1;
  }
  src = gst_element_get_static_pad (canvas, "src");
  gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_BUFFER, probe, NULL, NULL);
  loop = g_main_loop_new (NULL, FALSE);
  gst_element_set_state (pipe_, GST_STATE_PLAYING);
  g_timeout_add (1500, (GSourceFunc) tick, NULL);
  /* ticks at 1.5, 3.0, 5.0 and 8.0 s */
  g_timeout_add (3000, (GSourceFunc) tick, NULL);
  g_timeout_add (5000, (GSourceFunc) tick, NULL);
  g_timeout_add (8000, (GSourceFunc) tick, NULL);
  g_main_loop_run (loop);
  gst_element_set_state (pipe_, GST_STATE_NULL);
  printf ("%s\n", fails ? "FAILED" : "ALL PASS");
  return fails != 0;
}
