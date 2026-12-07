/* T1: pads added, rejected and removed while the pipeline plays (copy mode, live sources).
 * usage: t_pads [dump-file]   exit 0 = all checks pass */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gst/gst.h>

static int fails;
#define CHECK(c, ...) do { int ok_ = !!(c); printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); printf("\n"); fails += !ok_; } while (0)

static void
sleep_ms (int ms)
{
  g_usleep (ms * 1000);
}

static GstElement *
add_src (GstElement * pipe, GstElement * c, GstPad * pad, const char *pattern)
{
  GstElement *src = gst_element_factory_make ("videotestsrc", NULL);
  GstElement *cf = gst_element_factory_make ("capsfilter", NULL);
  GstCaps *caps = gst_caps_from_string ("video/x-raw,format=NV12,width=128,height=96,framerate=30/1");

  g_object_set (src, "is-live", TRUE, NULL);
  gst_util_set_object_arg (G_OBJECT (src), "pattern", pattern);
  g_object_set (cf, "caps", caps, NULL);
  gst_caps_unref (caps);
  gst_bin_add_many (GST_BIN (pipe), src, cf, NULL);
  gst_element_link (src, cf);
  gst_pad_link (gst_element_get_static_pad (cf, "src"), pad);
  gst_element_sync_state_with_parent (src);
  gst_element_sync_state_with_parent (cf);
  (void) c;
  return src;
}

int
main (int argc, char **argv)
{
  const char *dump = argc > 1 ? argv[1] : "/tmp/t_pads.nv12";
  GstElement *pipe, *c;
  GstPad *p0, *p1, *p2;
  gint x;
  char *desc;

  gst_init (&argc, &argv);
  desc = g_strdup_printf ("nucanvas name=c width=640 height=480 bg=0xff0000 dump-file=%s ! fakesink sync=false "
      "videotestsrc is-live=true pattern=smpte ! video/x-raw,format=NV12,width=128,height=96,framerate=30/1 ! c.sink_0 "
      "videotestsrc is-live=true pattern=ball ! video/x-raw,format=NV12,width=128,height=96,framerate=30/1 ! c.sink_1", dump);
  pipe = gst_parse_launch (desc, NULL);
  c = gst_bin_get_by_name (GST_BIN (pipe), "c");
  p0 = gst_element_get_static_pad (c, "sink_0");
  p1 = gst_element_get_static_pad (c, "sink_1");
  /* set before playing: in any order, validated at negotiation */
  g_object_set (p0, "xpos", 0, "ypos", 0, "width", 128, "height", 96, NULL);
  g_object_set (p1, "xpos", 128, "ypos", 0, "width", 128, "height", 96, NULL);
  gst_element_set_state (pipe, GST_STATE_PLAYING);
  sleep_ms (400);

  /* a third pad while playing */
  p2 = gst_element_request_pad_simple (c, "sink_%u");
  CHECK (p2 != NULL, "request pad while playing: %s", p2 ? GST_OBJECT_NAME (p2) : "-");
  g_object_set (p2, "xpos", 256, "ypos", 96, "width", 128, "height", 96, NULL);
  add_src (pipe, c, p2, "circular");
  sleep_ms (400);

  /* running: overlapping change is rejected, value unchanged */
  g_object_set (p1, "xpos", 100, NULL);
  g_object_get (p1, "xpos", &x, NULL);
  CHECK (x == 128, "overlapping xpos rejected while playing (xpos=%d)", x);
  g_object_set (p1, "xpos", 640, NULL);
  g_object_get (p1, "xpos", &x, NULL);
  CHECK (x == 128, "xpos outside the canvas rejected (xpos=%d)", x);
  g_object_set (p1, "xpos", 200, NULL);
  g_object_get (p1, "xpos", &x, NULL);
  CHECK (x == 200, "free xpos accepted (xpos=%d)", x);

  /* remove pad 0: its source goes away first, the cell is cleared to bg */
  {
    GstPad *peer = gst_pad_get_peer (p0);
    GstElement *cf = peer ? gst_pad_get_parent_element (peer) : NULL;

    if (peer) {
      gst_pad_unlink (peer, p0);
      gst_object_unref (peer);
    }
    gst_element_release_request_pad (c, p0);
    if (cf)
      gst_object_unref (cf);
  }
  sleep_ms (400);
  gst_element_set_state (pipe, GST_STATE_NULL);

  {
    FILE *f = fopen (dump, "rb");
    long fs = 640L * 480 * 3 / 2, n;
    unsigned char *buf = malloc (fs);
    int i, bgy = 0, other = 0;

    fseek (f, 0, SEEK_END);
    n = ftell (f) / fs;
    CHECK (n >= 10, "dumped %ld frames", n);
    fseek (f, (n - 1) * fs, SEEK_SET);
    if (fread (buf, 1, fs, f) != (size_t) fs)
      CHECK (0, "read last frame");
    fclose (f);
    for (i = 0; i < 96; i++) {
      int j;
      for (j = 0; j < 128; j++)
        bgy += buf[(0 + i) * 640 + j] == 82;
    }
    CHECK (bgy == 128 * 96, "released cell 0 is background again (%d/%d bg pixels)", bgy, 128 * 96);
    for (i = 0; i < 96; i++) {
      int j;
      for (j = 0; j < 128; j++)
        other += buf[(96 + i) * 640 + 256 + j] != 82;
    }
    CHECK (other > 1000, "cell 2 (added while playing) holds picture (%d non-bg pixels)", other);
    free (buf);
  }
  gst_object_unref (pipe);
  return fails ? 1 : 0;
}
