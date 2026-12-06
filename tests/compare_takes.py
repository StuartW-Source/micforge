#!/usr/bin/env python3
"""Compare a raw microphone take with what MicForge sent to apps (recorded at the same time).

    python3 -I tests/compare_takes.py raw.wav processed.wav

Checks what MicForge must do: word starts get through, nothing is turned down inside sentences that shouldn't
be, background noise is removed between phrases, no clipping, dropouts or clicks, steadier speech level, and
how far the processed sound lags. Standard library only (runs anywhere). Recordings stay local.
"""
import math
import struct
import sys
import wave


def load(path):
    w = wave.open(path)
    n, ch, sw, rate = w.getnframes(), w.getnchannels(), w.getsampwidth(), w.getframerate()
    raw = w.readframes(n)
    if sw == 2:
        d = struct.unpack('<%dh' % (n * ch), raw); full = 32768.0
    elif sw == 4:
        d = struct.unpack('<%di' % (n * ch), raw); full = 2147483648.0
    else:
        raise SystemExit(f"{path}: unsupported sample width {sw}")
    left = [d[i * ch] / full for i in range(n)]
    right = [d[i * ch + 1] / full for i in range(n)] if ch > 1 else left
    # Use the louder channel (interfaces often put the mic on one input only).
    el = sum(v * v for v in left[::50]); er = sum(v * v for v in right[::50])
    return (left if el >= er else right), rate


def frames_db(x, rate, ms=10):
    f = max(1, int(rate * ms / 1000))
    out = []
    for i in range(0, len(x) - f, f):
        e = 0.0
        for v in x[i:i + f]:
            e += v * v
        out.append(10 * math.log10(e / f + 1e-14))
    return out


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    x, rx = load(sys.argv[1])
    y, ry = load(sys.argv[2])
    print(f"raw {len(x) / rx:.1f} s @ {rx} Hz, processed {len(y) / ry:.1f} s @ {ry} Hz")
    fx, fy = frames_db(x, rx), frames_db(y, ry)

    # Align: the lag (10 ms steps, 0-600 ms) where the processed envelope best follows the raw one.
    best, lag = -1e18, 0
    n = min(len(fx), len(fy)) - 60
    mx = sum(fx[:n]) / n
    for L in range(0, 60):
        my = sum(fy[L:L + n]) / n
        c = sum((fx[i] - mx) * (fy[i + L] - my) for i in range(n))
        if c > best:
            best, lag = c, L
    print(f"processed lags raw by about {lag * 10} ms (includes both recorders' start offsets)")
    fy = fy[lag:]
    m = min(len(fx), len(fy))
    fx, fy = fx[:m], fy[:m]

    srt = sorted(fx)
    room, peak = srt[len(srt) // 10], srt[int(len(srt) * 0.98)]
    speech = [i for i in range(m) if fx[i] > peak - 25]
    print(f"raw: room {room:.1f} dB, speech peaks {peak:.1f} dB, speech in {100 * len(speech) / m:.0f}% of the take")
    if not speech:
        raise SystemExit("no speech found in the raw take")

    # Overall gain MicForge applied to speech (median difference on loud frames).
    # Upper quartile, so frames the gate shut (or that lost their start) don't drag the estimate down.
    loud = sorted(fy[i] - fx[i] for i in range(m) if fx[i] > peak - 12)
    gain = loud[(len(loud) * 3) // 4]
    print(f"MicForge's gain on speech: {gain:+.1f} dB (input gain + compressor make-up + auto level)")

    # Phrase starts: >= 300 ms quiet in the raw take, then a rise to speech level.
    print("\nphrase starts (first 60 ms; dB lost beyond the overall gain, after alignment):")
    quiet, worst_start = 0, 0.0
    starts = []
    for i in range(m):
        if fx[i] < peak - 30:
            quiet += 1
            continue
        # a real phrase, not a click: speech level for at least 3 of the next 5 frames (30 of 50 ms)
        if quiet >= 30 and fx[i] > peak - 25 and i + 6 < m and sum(1 for k in range(i, i + 5) if fx[k] > peak - 30) >= 3:
            ex = 10 * math.log10(sum(10 ** (fx[k] / 10) for k in range(i, i + 6)) / 6)
            ey = 10 * math.log10(sum(10 ** (fy[k] / 10) for k in range(i, i + 6)) / 6)
            loss = (ex + gain) - ey
            starts.append(loss)
            worst_start = max(worst_start, loss)
            flag = "  <-- clipped start" if loss > 6 else ""
            print(f"  {i / 100:6.2f} s  raw {ex:6.1f} dB  processed {ey:6.1f} dB  lost {loss:5.1f} dB{flag}")
        quiet = 0
    if not starts:
        print("  (none found: leave at least a third of a second of silence before phrases)")

    # Inside phrases: frames with speech within 150 ms either side, turned down > 6 dB beyond the gain.
    inside, dips = 0, []
    for i in range(15, m - 15):
        if fx[i] < peak - 20:
            continue
        if not (any(fx[i - k] > peak - 20 for k in range(1, 16)) and any(fx[i + k] > peak - 20 for k in range(1, 16))):
            continue
        inside += 1
        d = (fx[i] + gain) - fy[i]
        if d > 6:
            dips.append((i, d))
    print(f"\ninside sentences: {len(dips)} of {inside} frames turned down more than 6 dB beyond the gain"
          f" ({100 * len(dips) / max(1, inside):.1f}%)")
    shown = 0
    last = -10
    for i, d in dips:
        if i - last > 5 and shown < 12:
            print(f"  {i / 100:6.2f} s  {d:4.1f} dB down  (raw {fx[i]:.1f} dB)")
            shown += 1
        last = i

    # Between phrases: processed level where the raw take is at room level.
    gaps = [fy[i] for i in range(m) if fx[i] < room + 3]
    if gaps:
        g = sorted(gaps)[len(gaps) // 2]
        print(f"\nbetween phrases: processed {g:.1f} dB vs raw room {room:.1f} dB + gain {gain:+.1f}"
              f" -> background reduced by {room + gain - g:.1f} dB")

    # Level consistency: spread of speech level (loud half of speech frames).
    def spread(v):
        v = sorted(v)[len(v) // 2:]
        mu = sum(v) / len(v)
        return math.sqrt(sum((a - mu) ** 2 for a in v) / len(v))
    print(f"speech level spread: raw {spread([fx[i] for i in speech]):.1f} dB -> processed "
          f"{spread([fy[i] for i in speech]):.1f} dB (smaller = steadier)")

    # Faults in the processed take.
    clip = sum(1 for v in y if abs(v) >= 0.999)
    # Digital silence counts as a dropout only inside speech (between phrases the gate may output silence).
    speech_set = set(speech)
    zr = drops = 0
    for j, v in enumerate(y):
        if v == 0.0:
            zr += 1
        else:
            if zr >= int(ry * 0.003) and ((j * 100) // ry - lag) in speech_set:
                drops += 1
            zr = 0
    clicks = sum(1 for i in range(1, len(y)) if abs(y[i] - y[i - 1]) > 0.5)
    pk = max(abs(v) for v in y)
    print(f"processed peak {20 * math.log10(pk + 1e-12):.1f} dBFS; clipped samples {clip}; "
          f"silent gaps >= 3 ms inside speech (gate shut or dropout) {drops}; clicks {clicks}")

    verdict = []
    if starts and worst_start > 6: verdict.append(f"a phrase start lost {worst_start:.0f} dB")
    if inside and len(dips) / inside > 0.03: verdict.append(f"{100 * len(dips) / inside:.0f}% of in-sentence frames turned down")
    if clip: verdict.append("clipping")
    if clicks: verdict.append("clicks")
    print("\nverdict:", "OK" if not verdict else "; ".join(verdict))


if __name__ == "__main__":
    main()
