"""Plot all non-comparison/raw/filtered sounds in mic_tests with HPF + LPF and Log-HPS engine detection.

Combines:
- 2nd-order Butterworth BiquadFilter (HPF + LPF) from Source/utils/filter/filter.cpp
- Log-Harmonic Product Spectrum (Log-HPS) engine detection from test.py

Example:
    python plot_engine_sounds.py
    python plot_engine_sounds.py --hp 25 --lp 400 --time 7.0
    python plot_engine_sounds.py --hp 200 --lp 1200 --show
"""

import argparse
import math
from pathlib import Path

import matplotlib.pyplot as plt
import miniaudio
import numpy as np


AUDIO_EXTENSIONS = {".mp3", ".wav", ".flac", ".ogg"}
EXCLUDED_KEYWORDS = ("comparison", "filtered", "raw")

# Engine fundamental f0 search range from test.py: 25..95 Hz.
# With 4 harmonics in Log-HPS, 4 * 95 Hz = 380 Hz, so default HPF=25 Hz, LPF=400 Hz
# isolates the engine band while preserving harmonics 1..4 for Log-HPS.
DEFAULT_HIGH_PASS_HZ = 25.0
DEFAULT_LOW_PASS_HZ = 400.0
BUTTERWORTH_Q = 0.70710678118

HPS_SNAPSHOT_SEC = 7.0
HPS_WINDOW_SEC = 0.25
HPS_NFFT = 65536
HPS_NUM_HARMONICS = 4
HPS_MIN_HZ = 25.0
HPS_MAX_HZ = 95.0
HPS_MIN_PEAK_DIST_HZ = 8.0
HPS_PROMINENCE_DB = 6.0
DEFAULT_ENGINE_BAND_RATIO = 0.70
MIN_FUNDAMENTAL_BAND_RATIO = 0.05
MIN_ENGINE_RMS = 0.004


class BiquadFilter:
    """2nd-order Butterworth biquad filter matching Source/utils/filter/filter.cpp."""

    def __init__(self):
        self.b0 = 1.0
        self.b1 = 0.0
        self.b2 = 0.0
        self.a1 = 0.0
        self.a2 = 0.0

    def set_low_pass(self, sample_rate_hz: float, cutoff_hz: float) -> None:
        omega = 2.0 * math.pi * cutoff_hz / sample_rate_hz
        alpha = math.sin(omega) / (2.0 * BUTTERWORTH_Q)
        cosine = math.cos(omega)
        a0 = 1.0 + alpha

        self.b0 = (1.0 - cosine) / (2.0 * a0)
        self.b1 = (1.0 - cosine) / a0
        self.b2 = self.b0
        self.a1 = -2.0 * cosine / a0
        self.a2 = (1.0 - alpha) / a0

    def set_high_pass(self, sample_rate_hz: float, cutoff_hz: float) -> None:
        omega = 2.0 * math.pi * cutoff_hz / sample_rate_hz
        alpha = math.sin(omega) / (2.0 * BUTTERWORTH_Q)
        cosine = math.cos(omega)
        a0 = 1.0 + alpha

        self.b0 = (1.0 + cosine) / (2.0 * a0)
        self.b1 = -(1.0 + cosine) / a0
        self.b2 = self.b0
        self.a1 = -2.0 * cosine / a0
        self.a2 = (1.0 - alpha) / a0

    def process(self, samples: np.ndarray) -> np.ndarray:
        b0, b1, b2 = self.b0, self.b1, self.b2
        a1, a2 = self.a1, self.a2
        x1 = x2 = y1 = y2 = 0.0
        out = np.empty_like(samples, dtype=np.float64)
        for i, x in enumerate(samples.tolist()):
            y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2
            x2, x1 = x1, x
            y2, y1 = y1, y
            out[i] = y
        return out


def find_peaks_with_prominence(
    y: np.ndarray,
    prominence: float,
    distance: int,
) -> np.ndarray:
    """Pure-NumPy peak finder matching scipy.signal.find_peaks(prominence, distance)."""
    if len(y) < 3:
        return np.array([], dtype=int)

    candidates = np.where((y[1:-1] > y[:-2]) & (y[1:-1] >= y[2:]))[0] + 1
    if len(candidates) == 0:
        return np.array([], dtype=int)

    prominent = []
    for idx in candidates:
        val = y[idx]
        left_min = val
        for j in range(idx - 1, -1, -1):
            if y[j] > val:
                break
            if y[j] < left_min:
                left_min = y[j]

        right_min = val
        for j in range(idx + 1, len(y)):
            if y[j] > val:
                break
            if y[j] < right_min:
                right_min = y[j]

        if (val - max(left_min, right_min)) >= prominence:
            prominent.append(int(idx))

    if not prominent:
        return np.array([], dtype=int)

    prominent.sort(key=lambda i: y[i], reverse=True)
    selected = []
    for idx in prominent:
        if all(abs(idx - s) >= distance for s in selected):
            selected.append(idx)

    return np.array(sorted(selected), dtype=int)


def find_sound_files(directory: Path) -> list[Path]:
    """Return audio files in directory excluding comparison, filtered, or raw names."""
    files = []
    for path in sorted(directory.iterdir()):
        if not path.is_file():
            continue
        if path.suffix.lower() not in AUDIO_EXTENSIONS:
            continue
        lower_name = path.name.lower()
        if any(keyword in lower_name for keyword in EXCLUDED_KEYWORDS):
            continue
        files.append(path)
    return files


def load_audio_mono(path: Path) -> tuple[np.ndarray, int]:
    """Decode an audio file (MP3, WAV, FLAC, OGG) to normalized mono float64."""
    # Decode from bytes so non-ASCII filenames (e.g. Duży Garaż.mp3) work on Windows
    decoded = miniaudio.decode(
        path.read_bytes(),
        output_format=miniaudio.SampleFormat.FLOAT32,
        nchannels=1,
    )
    samples = np.frombuffer(decoded.samples, dtype=np.float32).astype(np.float64)
    if len(samples) == 0:
        raise ValueError(f"{path.name} contains no samples")
    peak = np.max(np.abs(samples))
    if peak > 0:
        samples = samples / peak
    return samples, decoded.sample_rate


def bandpass_engine_hz(
    samples: np.ndarray,
    sample_rate: int,
    high_pass_hz: float,
    low_pass_hz: float,
) -> np.ndarray:
    """Apply high-pass then low-pass biquad filters to isolate the engine Hz band."""
    if not (0.0 < high_pass_hz < low_pass_hz < sample_rate / 2.0):
        raise ValueError(
            f"Invalid filter cutoffs: HPF={high_pass_hz} Hz, LPF={low_pass_hz} Hz "
            f"for sample rate {sample_rate} Hz (must satisfy 0 < HPF < LPF < Nyquist)"
        )
    hpf = BiquadFilter()
    lpf = BiquadFilter()
    hpf.set_high_pass(sample_rate, high_pass_hz)
    lpf.set_low_pass(sample_rate, low_pass_hz)
    return lpf.process(hpf.process(samples))


def compute_spectrum(samples: np.ndarray, sample_rate: int) -> tuple[np.ndarray, np.ndarray]:
    """Compute Hanning-windowed FFT magnitude in dB."""
    window = np.hanning(len(samples))
    spectrum = np.fft.rfft(samples * window)
    frequencies = np.fft.rfftfreq(len(samples), 1.0 / sample_rate)
    magnitude_db = 20.0 * np.log10(np.maximum(np.abs(spectrum), 1e-12))
    return frequencies, magnitude_db


def select_snapshot(
    samples: np.ndarray,
    sample_rate: int,
    snapshot_sec: float,
) -> tuple[np.ndarray, float]:
    """Select a 250 ms window at snapshot_sec, falling back to the loudest window if needed."""
    win_len = max(1, min(len(samples), int(HPS_WINDOW_SEC * sample_rate)))
    start = int(snapshot_sec * sample_rate)

    if start + win_len <= len(samples):
        segment = samples[start:start + win_len]
        rms = float(np.sqrt(np.mean(segment ** 2)))
        if rms >= 1e-4:
            return segment, snapshot_sec

    # Fallback: pick the loudest 250 ms window
    hop = max(1, win_len // 4)
    best_start = 0
    best_energy = -1.0
    for idx in range(0, max(1, len(samples) - win_len + 1), hop):
        seg = samples[idx:idx + win_len]
        energy = float(np.dot(seg, seg))
        if energy > best_energy:
            best_energy = energy
            best_start = idx

    return samples[best_start:best_start + win_len], best_start / sample_rate


def compute_band_ratio(
    raw_segment: np.ndarray,
    sample_rate: int,
    low_hz: float,
    high_hz: float,
) -> float:
    """Fraction of total snapshot energy inside [low_hz, high_hz] (like main.cpp ENGINE_BAND_RATIO)."""
    windowed = raw_segment * np.hanning(len(raw_segment))
    mag = np.abs(np.fft.rfft(windowed, n=HPS_NFFT))
    freqs = np.fft.rfftfreq(HPS_NFFT, d=1.0 / sample_rate)
    energy = mag ** 2
    total = float(np.sum(energy))
    if total <= 0.0:
        return 0.0
    band = float(np.sum(energy[(freqs >= low_hz) & (freqs <= high_hz)]))
    return band / total


def detect_engines_log_hps(
    filtered_samples: np.ndarray,
    raw_samples: np.ndarray,
    sample_rate: int,
    high_pass_hz: float,
    low_pass_hz: float,
    snapshot_sec: float = HPS_SNAPSHOT_SEC,
    min_band_ratio: float = DEFAULT_ENGINE_BAND_RATIO,
) -> tuple[np.ndarray, np.ndarray, list[float], float, float, float, bool]:
    """Detect engine fundamental frequencies using Log-HPS gated by band ratios and RMS."""
    segment, used_sec = select_snapshot(filtered_samples, sample_rate, snapshot_sec)
    win_len = len(segment)
    start_idx = int(used_sec * sample_rate)
    raw_segment = raw_samples[start_idx:start_idx + win_len]

    filt_rms = float(np.sqrt(np.mean(segment ** 2)))
    band_ratio = compute_band_ratio(raw_segment, sample_rate, high_pass_hz, low_pass_hz)
    # Require actual energy in the fundamental search band (25..120 Hz), not just >120 Hz pads/chords
    f0_band_ratio = compute_band_ratio(raw_segment, sample_rate, HPS_MIN_HZ, 120.0)
    gate_passed = (
        (filt_rms >= MIN_ENGINE_RMS)
        and (band_ratio >= min_band_ratio)
        and (f0_band_ratio >= MIN_FUNDAMENTAL_BAND_RATIO)
    )

    windowed = segment * np.hanning(win_len)
    mag = np.abs(np.fft.rfft(windowed, n=HPS_NFFT))
    freqs = np.fft.rfftfreq(HPS_NFFT, d=1.0 / sample_rate)

    max_len = len(mag) // HPS_NUM_HARMONICS
    log_hps = np.log10(mag[:max_len] + 1e-12)
    for h in range(2, HPS_NUM_HARMONICS + 1):
        log_hps += np.log10(mag[::h][:max_len] + 1e-12)

    hps_freqs = freqs[:max_len]
    mask = (hps_freqs >= HPS_MIN_HZ) & (hps_freqs <= HPS_MAX_HZ)
    f_sub = hps_freqs[mask]
    if len(f_sub) == 0:
        return f_sub, np.array([]), [], used_sec, band_ratio, f0_band_ratio, gate_passed

    hps_db = 20.0 * (log_hps[mask] / HPS_NUM_HARMONICS)
    hps_db -= np.max(hps_db)

    if not gate_passed:
        return f_sub, hps_db, [], used_sec, band_ratio, f0_band_ratio, gate_passed

    min_dist_bins = max(1, int(HPS_MIN_PEAK_DIST_HZ / (sample_rate / HPS_NFFT)))
    peaks = find_peaks_with_prominence(hps_db, prominence=HPS_PROMINENCE_DB, distance=min_dist_bins)

    # Process peaks strongest-first so a weak subharmonic cannot suppress the 0 dB fundamental
    peaks_by_strength = sorted(peaks, key=lambda idx: hps_db[idx], reverse=True)
    true_f0s: list[float] = []
    for idx in peaks_by_strength:
        f = float(f_sub[idx])
        if not any(np.isclose(f, ratio * base_f, rtol=0.05)
                   for base_f in true_f0s for ratio in (0.5, 1.0 / 1.5, 1.5, 2.0)):
            true_f0s.append(f)
    true_f0s.sort()

    return f_sub, hps_db, true_f0s, used_sec, band_ratio, f0_band_ratio, gate_passed


def short_name(name: str, max_len: int = 42) -> str:
    return name if len(name) <= max_len else name[:max_len - 3] + "..."


def plot_all_sounds(
    directory: Path,
    high_pass_hz: float,
    low_pass_hz: float,
    snapshot_sec: float,
    min_band_ratio: float,
    target_file: Path | None,
    output_path: Path | None,
    show: bool,
) -> None:
    if target_file is not None:
        resolved = target_file if target_file.is_absolute() else directory / target_file
        if not resolved.is_file():
            raise FileNotFoundError(f"Target audio file not found: {resolved}")
        sound_files = [resolved]
    else:
        sound_files = find_sound_files(directory)
        if not sound_files:
            raise FileNotFoundError(f"No matching audio files found in {directory}")

    print(
        f"Found {len(sound_files)} sound(s); applying HPF={high_pass_hz:g} Hz, "
        f"LPF={low_pass_hz:g} Hz, band_ratio>={min_band_ratio:.2f}, Log-HPS@{snapshot_sec:g}s..."
    )

    n_files = len(sound_files)
    fig, axes = plt.subplots(
        n_files,
        3,
        figsize=(17, 3.4 * n_files),
        constrained_layout=True,
    )
    if n_files == 1:
        axes = np.array([axes])

    freq_limit = max(low_pass_hz * 1.5, 500.0)

    for row, path in enumerate(sound_files):
        samples, sr = load_audio_mono(path)
        filtered = bandpass_engine_hz(samples, sr, high_pass_hz, low_pass_hz)
        time_s = np.arange(len(filtered)) / sr

        freqs, mag_db = compute_spectrum(filtered, sr)
        f_sub, hps_db, true_f0s, used_sec, band_ratio, f0_band_ratio, gate_passed = detect_engines_log_hps(
            filtered, samples, sr, high_pass_hz, low_pass_hz, snapshot_sec, min_band_ratio
        )

        if gate_passed:
            status = "PASS"
            reject_reason = ""
        elif band_ratio < min_band_ratio:
            status = f"REJECTED (band={band_ratio:.2f} < {min_band_ratio:.2f})"
            reject_reason = f"band ratio {band_ratio:.2f} < {min_band_ratio:.2f}"
        elif f0_band_ratio < MIN_FUNDAMENTAL_BAND_RATIO:
            status = f"REJECTED (f0_band={f0_band_ratio:.3f} < {MIN_FUNDAMENTAL_BAND_RATIO:.2f})"
            reject_reason = f"f0 band {f0_band_ratio:.3f} < {MIN_FUNDAMENTAL_BAND_RATIO:.2f}"
        else:
            status = "REJECTED (low RMS)"
            reject_reason = "low RMS"

        print(f"  {path.name} ({sr} Hz, {len(samples)/sr:.2f}s, t={used_sec:.2f}s, "
              f"band={band_ratio:.2f}, f0_band={f0_band_ratio:.3f} [{status}]): {len(true_f0s)} engine(s)")
        for i, f0 in enumerate(true_f0s, 1):
            print(f"    engine #{i}: f0 = {f0:.1f} Hz (~{f0 * 120:.0f} RPM)")

        wave_ax, spec_ax, hps_ax = axes[row, 0], axes[row, 1], axes[row, 2]
        label_name = short_name(path.name)

        wave_ax.plot(time_s, filtered, linewidth=0.5, color="tab:blue")
        wave_ax.set_title(f"Filtered: {label_name}", fontsize=9.5)
        wave_ax.set_xlabel("Time [s]")
        wave_ax.set_ylabel("Amplitude")
        wave_ax.grid(True, alpha=0.3)

        zoom_mask = freqs <= min(freq_limit, sr / 2.0)
        spec_ax.plot(freqs[zoom_mask], mag_db[zoom_mask], linewidth=0.8, color="tab:green")
        spec_ax.axvline(high_pass_hz, color="tab:orange", linestyle="--", label=f"HPF {high_pass_hz:g} Hz")
        spec_ax.axvline(low_pass_hz, color="tab:red", linestyle="--", label=f"LPF {low_pass_hz:g} Hz")
        spec_ax.set_xlim(0, min(freq_limit, sr / 2.0))
        spec_ax.set_title(f"Spectrum ({high_pass_hz:g}-{low_pass_hz:g} Hz)", fontsize=9.5)
        spec_ax.set_xlabel("Frequency [Hz]")
        spec_ax.set_ylabel("Magnitude [dB]")
        spec_ax.grid(True, alpha=0.3)
        spec_ax.legend(fontsize=8, loc="upper right")

        if len(f_sub) > 0:
            hps_ax.plot(f_sub, hps_db, linewidth=1.0, label=f"Log-HPS (band={band_ratio:.2f})")
            if true_f0s:
                peak_vals = [hps_db[int(np.argmin(np.abs(f_sub - f)))] for f in true_f0s]
                hps_ax.plot(true_f0s, peak_vals, "ro", markersize=7,
                            label=f"Engines ({len(true_f0s)}): " + ", ".join(f"{f:.1f}Hz" for f in true_f0s))
            elif not gate_passed:
                hps_ax.text(
                    0.5, 0.5,
                    f"No engine\n({reject_reason})",
                    transform=hps_ax.transAxes,
                    ha="center", va="center",
                    fontsize=9, color="tab:red",
                    bbox=dict(boxstyle="round,pad=0.3", facecolor="white", alpha=0.85, edgecolor="tab:red"),
                )
            hps_ax.set_xlim(HPS_MIN_HZ, HPS_MAX_HZ)
            hps_ax.legend(fontsize=7.5, loc="lower right")
        hps_ax.set_title(f"Log-HPS Engine Check (t={used_sec:.2f}s)", fontsize=9.5)
        hps_ax.set_xlabel("Fundamental f0 [Hz]")
        hps_ax.set_ylabel("Rel. Harmonic [dB]")
        hps_ax.grid(True, alpha=0.3)

    fig.suptitle(
        f"Engine Hz Filtered Sounds + Log-HPS Detection (HPF={high_pass_hz:g} Hz, LPF={low_pass_hz:g} Hz)",
        fontsize=12.5,
        fontweight="bold",
    )

    if output_path is not None:
        fig.savefig(output_path, dpi=150)
        print(f"Saved plot to {output_path}")

    if show or output_path is None:
        plt.show()


def main() -> None:
    base_dir = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--dir",
        type=Path,
        default=base_dir,
        help="Directory containing sound files (default: mic_tests)",
    )
    parser.add_argument(
        "--hp",
        type=float,
        default=DEFAULT_HIGH_PASS_HZ,
        help=f"High-pass cutoff in Hz (default: {DEFAULT_HIGH_PASS_HZ})",
    )
    parser.add_argument(
        "--lp",
        type=float,
        default=DEFAULT_LOW_PASS_HZ,
        help=f"Low-pass cutoff in Hz (default: {DEFAULT_LOW_PASS_HZ})",
    )
    parser.add_argument(
        "--time",
        type=float,
        default=HPS_SNAPSHOT_SEC,
        help=f"Snapshot time in seconds for Log-HPS (default: {HPS_SNAPSHOT_SEC})",
    )
    parser.add_argument(
        "--file",
        type=Path,
        default=None,
        help="Optional single audio file to process instead of scanning the directory",
    )
    parser.add_argument(
        "--band-ratio",
        type=float,
        default=DEFAULT_ENGINE_BAND_RATIO,
        help=f"Minimum [HPF, LPF] energy ratio required to accept an engine (default: {DEFAULT_ENGINE_BAND_RATIO})",
    )
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=base_dir / "engine_sounds_filtered.png",
        help="Output PNG path (default: engine_sounds_filtered.png)",
    )
    parser.add_argument(
        "--show",
        action="store_true",
        help="Also open an interactive matplotlib window",
    )
    args = parser.parse_args()
    plot_all_sounds(
        args.dir,
        args.hp,
        args.lp,
        args.time,
        args.band_ratio,
        args.file,
        args.output,
        args.show,
    )


if __name__ == "__main__":
    main()
