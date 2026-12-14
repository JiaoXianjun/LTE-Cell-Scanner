#ifndef AIRSPY_CAPTURE_H
#define AIRSPY_CAPTURE_H

// Capture IQ natively from an Airspy (R2/Mini), resample to 1.92 MS/s,
// and write it in LTE-Cell-Scanner's --loadbin format (int8 + header).
// serial: 64-bit serial as hex ("0x..." or bare) or NULL/"" for the first device.
// rate_hz: 0 = auto-pick the highest supported rate (6 MS/s Mini, 10 MS/s R2).
// Returns 0 on success.
int airspy_capture_to_bin(const char* serial, double freq_hz, uint32_t rate_hz,
                          int lna, int mix, int vga, double seconds,
                          const char* out_path);

#endif
