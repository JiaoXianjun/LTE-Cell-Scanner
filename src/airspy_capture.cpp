// Native Airspy capture for LTE-Cell-Scanner.
//
// The searcher's PSS path is happiest at 1.92 MS/s, so we capture at the
// Airspy's native rate (6 MS/s Mini, 10 MS/s R2) and resample with
// libsamplerate, then write the existing int8+header loadbin format.
#include <itpp/itbase.h>
#include <vector>
#include <complex>
#include <ostream>
#include <string>

#include "common.h"

#ifdef HAVE_AIRSPY

#include <libairspy/airspy.h>
#include <samplerate.h>

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <mutex>
#include <condition_variable>
#include <chrono>

#include "airspy_capture.h"

static const double AIRSPY_MAGIC[8] = {
  73492.215, -0.7923597, -189978508, 93.126712,
  -53243.129, 0.0008123898, -6.0098321, 237.09983
};

struct AirspyCtx {
  std::mutex m;
  std::condition_variable cv;
  std::vector<int16_t> samples;
};

static int airspy_rx_cb(airspy_transfer* t) {
  AirspyCtx* c = (AirspyCtx*)t->ctx;
  const int16_t* s = (const int16_t*)t->samples;
  size_t n = (size_t)t->sample_count * 2;  // I/Q pairs
  {
    std::lock_guard<std::mutex> lk(c->m);
    c->samples.insert(c->samples.end(), s, s + n);
  }
  c->cv.notify_all();
  return 0;
}

static uint64_t parse_serial(const char* s) {
  if (!s || !*s) return 0;
  const char* p = strrchr(s, ':');
  if (p) s = p + 1;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
  return strtoull(s, NULL, 16);
}

int airspy_capture_to_bin(const char* serial, double freq_hz, uint32_t rate_hz,
                          int lna, int mix, int vga, double seconds,
                          const char* out_path) {
  airspy_device* dev = NULL;
  uint64_t sn = parse_serial(serial);
  int rc = sn ? airspy_open_sn(&dev, sn) : airspy_open(&dev);
  if (rc != AIRSPY_SUCCESS) {
    fprintf(stderr, "airspy_capture: open failed: %s (%d)\n", airspy_error_name((airspy_error)rc), rc);
    return 1;
  }

  airspy_set_sample_type(dev, AIRSPY_SAMPLE_INT16_IQ);

  if (rate_hz == 0) {
    uint32_t n = 0;
    airspy_get_samplerates(dev, &n, 0);
    if (n > 0) {
      std::vector<uint32_t> rates(n);
      airspy_get_samplerates(dev, rates.data(), n);
      uint32_t best = 0;
      for (uint32_t r : rates) if (r > best) best = r;
      rate_hz = best;
    }
  }
  if (rate_hz == 0) rate_hz = 6000000;

  airspy_set_samplerate(dev, rate_hz);
  airspy_set_lna_gain(dev, lna);
  airspy_set_mixer_gain(dev, mix);
  airspy_set_vga_gain(dev, vga);
  airspy_set_freq(dev, (uint32_t)freq_hz);

  AirspyCtx ctx;
  rc = airspy_start_rx(dev, airspy_rx_cb, &ctx);
  if (rc != AIRSPY_SUCCESS) {
    fprintf(stderr, "airspy_capture: start_rx failed: %s (%d)\n", airspy_error_name((airspy_error)rc), rc);
    airspy_close(dev);
    return 1;
  }

  size_t target = (size_t)(seconds * (double)rate_hz) * 2;  // int16 values
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds((int)(seconds + 5));
  {
    std::unique_lock<std::mutex> lk(ctx.m);
    while (ctx.samples.size() < target) {
      if (ctx.cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
    }
  }
  airspy_stop_rx(dev);
  airspy_close(dev);

  size_t nframes;
  {
    std::lock_guard<std::mutex> lk(ctx.m);
    nframes = ctx.samples.size() / 2;
  }
  if (nframes < 1024) {
    fprintf(stderr, "airspy_capture: too few samples (%zu)\n", nframes);
    return 1;
  }

  // Resample 2-channel (I/Q) float stream to 1.92 MS/s.
  std::vector<float> in(nframes * 2);
  for (size_t i = 0; i < in.size(); i++)
    in[i] = (float)ctx.samples[i] / 32768.0f;

  const double target_rate = 1920000.0;
  double ratio = target_rate / (double)rate_hz;
  size_t out_frames = (size_t)((double)nframes * ratio) + 32;
  std::vector<float> out(out_frames * 2);

  SRC_DATA sd;
  memset(&sd, 0, sizeof(sd));
  sd.data_in = in.data();
  sd.input_frames = (long)nframes;
  sd.data_out = out.data();
  sd.output_frames = (long)out_frames;
  sd.src_ratio = ratio;
  sd.end_of_input = 1;
  int src_err = src_simple(&sd, SRC_SINC_BEST_QUALITY, 2);
  if (src_err) {
    fprintf(stderr, "airspy_capture: resample failed: %s\n", src_strerror(src_err));
    return 1;
  }
  size_t gen = (size_t)sd.output_frames_gen;

  std::vector<uint8_t> u8(gen * 2);
  for (size_t i = 0; i < u8.size(); i++) {
    long v = lrintf(out[i] * 128.0f);
    if (v > 127) v = 127;
    if (v < -128) v = -128;
    u8[i] = (uint8_t)(v + 128);
  }

  FILE* f = fopen(out_path, "wb");
  if (!f) {
    fprintf(stderr, "airspy_capture: cannot write %s\n", out_path);
    return 1;
  }
  uint64_t vals[8] = {
    (uint64_t)freq_hz, (uint64_t)freq_hz,
    (uint64_t)target_rate, (uint64_t)target_rate,
    0, 0, 0, 0
  };
  for (int i = 0; i < 8; i++) {
    fwrite(&AIRSPY_MAGIC[i], sizeof(double), 1, f);
    fwrite(&vals[i], sizeof(uint64_t), 1, f);
  }
  fwrite(u8.data(), 1, u8.size(), f);
  fclose(f);

  fprintf(stderr,
          "airspy_capture: %s %.3f MHz @ %u S/s -> %.3f MHz @ 1.92 MS/s, %zu samples\n",
          serial && *serial ? serial : "(first)", freq_hz / 1e6, rate_hz,
          freq_hz / 1e6, gen);
  return 0;
}

#else

int airspy_capture_to_bin(const char*, double, uint32_t, int, int, int, double, const char*) {
  return 1;
}

#endif
