/* Smoke test of an installed AviSynth+ on macOS (the .pkg of build_release.bat), through the C API.
 *
 *   clang -std=c11 -I/usr/local/include/avisynth test_avs.c -L/usr/local/lib -lavisynth \
 *         -Wl,-rpath,/usr/local/lib -o test_avs && ./test_avs
 *
 * Checks: the core loads, its version; the bundled plugins were autoloaded from /usr/local/lib/avisynth;
 * Expr gives the known values (plain and relative pixels); the Expr JIT (NEON on arm64, SSE/AVX on x86_64)
 * gives the same frame as the C path (SetMaxCPU("none")); ImageWriter -> ImageReader round trip (DevIL inside
 * ImageSeq); TimeStretch delivers audio. Exit code 0: everything passed.
 */
#include <avisynth_c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond, ...) do { if (cond) { printf("  ok    "); } else { printf("  FAIL  "); failures++; } \
                              printf(__VA_ARGS__); printf("\n"); } while (0)

static AVS_ScriptEnvironment* new_env(void) {
  AVS_ScriptEnvironment* env = avs_create_script_environment(AVISYNTH_INTERFACE_VERSION);
  if (!env) { printf("FAIL  avs_create_script_environment returned NULL\n"); exit(2); }
  const char* err = avs_get_error(env);
  if (err) { printf("FAIL  environment: %s\n", err); exit(2); }
  return env;
}

/* evaluates a script; returns the value (caller releases), prints the error */
static AVS_Value eval(AVS_ScriptEnvironment* env, const char* script) {
  AVS_Value v = avs_invoke(env, "Eval", avs_new_value_string(script), NULL);
  if (avs_is_error(v))
    printf("        script error: %s\n        in: %s\n", avs_as_error(v), script);
  return v;
}

/* the Y (or first) plane of frame 0 of a script's clip, copied; NULL on error */
static unsigned char* frame0(AVS_ScriptEnvironment* env, const char* script, int* w, int* h) {
  AVS_Value v = eval(env, script);
  if (!avs_is_clip(v)) { avs_release_value(v); return NULL; }
  AVS_Clip* clip = avs_take_clip(v, env);
  avs_release_value(v);
  const AVS_VideoInfo* vi = avs_get_video_info(clip);
  int bytes = avs_bits_per_component(vi) > 8 ? (avs_bits_per_component(vi) == 32 ? 4 : 2) : 1;
  int rowbytes = vi->width * bytes * (avs_is_rgb24(vi) ? 3 : avs_is_rgb32(vi) ? 4 : 1);
  *w = rowbytes; *h = vi->height;
  AVS_VideoFrame* f = avs_get_frame(clip, 0);
  unsigned char* out = NULL;
  if (f) {
    int plane = avs_is_planar(vi) ? AVS_PLANAR_Y : 0;
    const BYTE* p = avs_get_read_ptr_p(f, plane);
    int pitch = avs_get_pitch_p(f, plane);
    out = malloc((size_t)rowbytes * vi->height);
    for (int y = 0; y < vi->height; y++) memcpy(out + (size_t)y * rowbytes, p + (size_t)y * pitch, rowbytes);
    avs_release_video_frame(f);
  } else {
    printf("        avs_get_frame failed: %s\n", avs_get_error(env) ? avs_get_error(env) : "?");
  }
  avs_release_clip(clip);
  return out;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0); /* every line reaches the log, even before a crash */
  puts("Creating the environment");
  AVS_ScriptEnvironment* env = new_env();

  printf("Core\n");
  AVS_Value v = eval(env, "VersionString()");
  CHECK(avs_as_string(v) != NULL, "VersionString: %s", avs_as_string(v) ? avs_as_string(v) : "-");
  avs_release_value(v);
  v = eval(env, "\"CPU: \" + String(GetProcessInfo(0)) + \"-bit process\"");
  if (avs_as_string(v)) printf("        %s\n", avs_as_string(v));
  avs_release_value(v);

  printf("Plugins autoloaded from /usr/local/lib/avisynth\n");
  const char* funcs[][2] = { { "ConvertStacked", "ConvertFromStacked" }, { "Shibatch", "SSRC" },
                             { "TimeStretch", "TimeStretch" }, { "ImageSeq", "ImageReader" } };
  for (int i = 0; i < 4; i++)
    CHECK(avs_function_exists(env, funcs[i][1]), "%-14s (%s)", funcs[i][0], funcs[i][1]);

  printf("Expr\n");
  int w, h;
  unsigned char* a = frame0(env, "BlankClip(width=64, height=16, pixel_type=\"Y8\", color_yuv=$800000).Expr(\"x 2 / 10 +\")", &w, &h);
  CHECK(a && a[0] == 74 && a[w * h - 1] == 74, "x 2 / 10 + on Y=128: %d (want 74)", a ? a[0] : -1);
  free(a);
  /* a ramp (sx), then relative pixels: (x[-1] + x[1]) / 2 = sx in the middle */
  const char* rel = "BlankClip(width=64, height=16, pixel_type=\"Y8\").Expr(\"sx\").Expr(\"x[-1,0] x[1,0] + 2 /\")";
  a = frame0(env, rel, &w, &h);
  CHECK(a && a[10] == 10 && a[40] == 40, "relative pixels x[-1,0] x[1,0] + 2 /: %d %d (want 10 40)", a ? a[10] : -1, a ? a[40] : -1);
  free(a);

  /* JIT == C on this machine: the same scripts in a fresh environment with SetMaxCPU("none") */
  const char* jit_scripts[] = {
    "BlankClip(width=640, height=360, pixel_type=\"YV12\").Expr(\"sx sy * 255 %\").Expr(\"x x[1,1] max x[-2,0] min 3 * 7 + 255 min\")",
    "BlankClip(width=640, height=360, pixel_type=\"YUV420P16\").Expr(\"sx 97 * sy 31 * + 65535 %\").Expr(\"x[-1,-1] x[1,1] + 2 / x - abs 4 *\")",
    "BlankClip(width=320, height=180, pixel_type=\"Y32\").Expr(\"sx 0.01 * sy 0.02 * +\").Expr(\"x 0.5 > x 2 * x 0.25 - ?\")",
  };
  AVS_ScriptEnvironment* envc = new_env();
  v = eval(envc, "SetMaxCPU(\"none\")");
  avs_release_value(v);
  for (int i = 0; i < 3; i++) {
    int w1, h1, w2, h2;
    unsigned char* j = frame0(env, jit_scripts[i], &w1, &h1);
    unsigned char* c = frame0(envc, jit_scripts[i], &w2, &h2);
    int same = j && c && w1 == w2 && h1 == h2 && memcmp(j, c, (size_t)w1 * h1) == 0;
    CHECK(same, "JIT == C, script %d (%s)", i + 1, i == 0 ? "8 bit" : i == 1 ? "16 bit" : "float");
    free(j); free(c);
  }
  avs_delete_script_environment(envc);

  printf("ImageSeq (DevIL)\n");
  v = eval(env, "BlankClip(length=1, width=32, height=8, pixel_type=\"RGB24\", color=$FF8000).ImageWriter(\"/tmp/avs_pkg_test_\", 0, 0, \"png\")");
  if (avs_is_clip(v)) {
    AVS_Clip* clip = avs_take_clip(v, env);
    AVS_VideoFrame* f = avs_get_frame(clip, 0);   /* writes /tmp/avs_pkg_test_000000.png */
    if (f) avs_release_video_frame(f);
    avs_release_clip(clip);
  }
  avs_release_value(v);
  a = frame0(env, "ImageReader(\"/tmp/avs_pkg_test_%06d.png\", 0, 0, pixel_type=\"RGB24\")", &w, &h);
  /* RGB24 is B, G, R in memory */
  CHECK(a && a[0] == 0x00 && a[1] == 0x80 && a[2] == 0xFF, "PNG written and read back: B G R = %d %d %d (want 0 128 255)",
        a ? a[0] : -1, a ? a[1] : -1, a ? a[2] : -1);
  free(a);

  printf("TimeStretch (SoundTouch)\n");
  v = eval(env, "BlankClip(length=100, audio_rate=48000, channels=2, sample_type=\"float\").TimeStretch(tempo=120)");
  if (avs_is_clip(v)) {
    AVS_Clip* clip = avs_take_clip(v, env);
    float buf[2 * 4800];
    int r = avs_get_audio(clip, buf, 0, 4800);
    CHECK(r == 0, "4800 samples delivered (avs_get_audio returned %d)", r);
    avs_release_clip(clip);
  } else {
    CHECK(0, "TimeStretch clip");
  }
  avs_release_value(v);

  avs_delete_script_environment(env);
  printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
  return failures ? 1 : 0;
}
