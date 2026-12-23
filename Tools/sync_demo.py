#!/usr/bin/env python3
"""Can this sound track go with the demo video, and with which offset and speed?
  sync_demo.py <video> <audio.flac> ...
Needs ffmpeg and: pip install numpy scipy librosa. Reads the files only.

picture time = offset + sound time x speed   (first line of the track's sync.txt on the card, VideoPlayer.cpp)

1. Same recording: 8 s windows of the track are looked for in the sound of the video (waveform correlation).
2. Remix: harmony + melody (chroma) of the whole track against the video's, for all offsets and speeds 0.70..1.43; then the
   attacks (onsets) refine offset and speed. Each 20 s part is then checked alone: does it match best where the
   global line puts it? "Parties en place" tells how much of the song follows the structure of the video.
"""
import subprocess, sys, os
from concurrent.futures import ProcessPoolExecutor
import numpy as np, scipy.signal as sg, librosa

SR, HOP, COARSE = 22050, 128, 16                 # onsets every 5.8 ms, chroma every 93 ms

def load(path):
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-vn', '-ac', '1', '-ar', str(SR), '-f', 'f32le', '-'],
                         capture_output=True, check=True).stdout
    return np.frombuffer(raw, '<f4').astype(np.float32)

def features(y):
    hop = HOP * COARSE
    c = librosa.feature.chroma_cqt(y=y, sr=SR, hop_length=hop, bins_per_octave=36)
    c = np.log1p(5 * c)
    c = sg.detrend(c - c.mean(0), axis=1, type='constant')
    c /= np.linalg.norm(c, axis=0) + 1e-3
    o = librosa.onset.onset_strength(y=y, sr=SR, hop_length=HOP)
    o = np.maximum(o - sg.fftconvolve(o, np.ones(173) / 173, 'same'), 0)
    return c, o / (o.std() + 1e-9)

def stretch(c, speed):                           # track frames resampled on the video's time axis
    n = int(c.shape[-1] * speed)
    x = np.arange(n) / speed
    return np.array([np.interp(x, np.arange(c.shape[-1]), r) for r in np.atleast_2d(c)])

def xcorr(ref, trk):                             # score for each lag (frames of ref), mean over the overlap
    n = ref.shape[1] + trk.shape[1]
    f = np.fft.irfft((np.fft.rfft(ref, n) * np.conj(np.fft.rfft(trk, n))).sum(0), n)
    lags = np.arange(-trk.shape[1] + 1, ref.shape[1])
    s = f[lags % n]
    over = np.minimum(ref.shape[1], lags + trk.shape[1]) - np.maximum(0, lags)
    return lags, s, over

def exact(ref, y):
    pts, W = [], 8 * SR
    ref, y = ref.astype(float), y.astype(float)
    cs = np.concatenate([[0], np.cumsum(ref ** 2)])
    e = np.sqrt(np.maximum(cs[W:] - cs[:-W], W * 1e-6))
    for t in np.linspace(5 * SR, len(y) - W - 5 * SR, 12).astype(int):
        w = y[t:t + W]
        x = sg.fftconvolve(ref, w[::-1], 'valid') / (e * np.linalg.norm(w) + 1e-9)
        k = int(np.argmax(np.abs(x)))
        pts.append((t / SR, k / SR, abs(x[k])))
    return np.array(pts)

def analyse(args):
    video, path = args
    ref, y = load(video), load(path)
    dv, d = len(ref) / SR, len(y) / SR
    r = {'name': os.path.basename(path), 'dur': d, 'video': dv}
    p = exact(ref, y)
    good = p[p[:, 2] > 0.25]
    if len(good) >= 4:
        off = np.median(good[:, 1] - good[:, 0])
        ok = np.abs(good[:, 1] - good[:, 0] - off) < 0.02
        r['wave'] = (int(ok.sum()), len(p), off, float(np.median(good[ok, 2])) if ok.any() else 0)
    (cr, on_r), (ct, on_t) = features(ref), features(y)
    fr = SR / (HOP * COARSE)
    best, by_speed = [], []
    # Key first (a remix may be transposed), on a coarser grid of speeds
    def peak(trk, sp):
        lags, s, over = xcorr(cr, stretch(trk, sp))
        return np.where(over > 60 * fr, s / np.sqrt(over * min(cr.shape[1], trk.shape[1] * sp)), -1).max()
    keys = [max(peak(np.roll(ct, k, 0), sp) for sp in np.arange(0.70, 1.43, 0.005)) for k in range(12)]
    key = int(np.argmax(keys)); ct = np.roll(ct, key, 0); r['key'] = (-key + 5) % 12 - 5
    for sp in np.arange(0.70, 1.43, 0.0025):
        lags, s, over = xcorr(cr, stretch(ct, sp))
        s = np.where(over > 60 * fr, s / np.sqrt(over * min(cr.shape[1], ct.shape[1] * sp)), -1)
        k = int(np.argmax(s))
        by_speed.append(s[k]); best.append((s[k], sp, lags[k] / fr))
    best.sort(reverse=True)
    score, sp, off = best[0]
    r['chroma'] = score; r['noise'] = float(np.median(by_speed))
    # Refinement on the attacks
    fo = SR / HOP
    top = (-1,)
    smooth = sg.windows.gaussian(9, 2)
    a, b = np.convolve(on_r, smooth, 'same')[None], np.convolve(on_t, smooth, 'same')
    for s2 in np.arange(sp - 0.004, sp + 0.004, 0.0002):
        lags, s, over = xcorr(a, stretch(b, s2))
        m = np.abs(lags / fo - off) < 0.35
        k = int(np.argmax(np.where(m, s, -1)))
        if s[k] > top[0]: top = (s[k], s2, lags[k] / fo)
    sp, off = float(top[1]), float(top[2])
    if abs(sp - 1) < 0.0006:                     # same tempo: exactly 1
        lags, s, _ = xcorr(a, b[None]); m = np.abs(lags / fo - off) < 0.35
        sp, off = 1.0, float(lags[int(np.argmax(np.where(m, s, -1)))] / fo)
    if 'wave' in r and r['wave'][0] >= 6: sp, off = 1.0, float(r['wave'][2])
    r['speed'], r['offset'] = sp, off
    # Each 20 s part alone, at that speed
    st, L, parts = stretch(ct, sp), int(20 * fr), []
    for i in range(0, st.shape[1] - L // 2, L):
        seg = st[:, i:i + L]
        want = i + off * fr
        if want < 0 or want + seg.shape[1] > cr.shape[1]: parts.append('-'); continue
        lags, s, over = xcorr(cr, seg)
        s = np.where(over >= seg.shape[1], s, -1e9) / seg.shape[1]
        here = s[np.abs(lags - want) <= 3].max()
        parts.append('O' if here >= 0.93 * s.max() and here > 0.15 else 'o' if here > 0.75 * s.max() and here > 0.1 else 'x')
    r['parts'] = ''.join(parts)
    r['tempo'] = float(np.atleast_1d(librosa.feature.tempo(onset_envelope=on_t, sr=SR, hop_length=HOP))[0])
    return r

if __name__ == '__main__':
    if len(sys.argv) < 3: sys.exit(__doc__)
    with ProcessPoolExecutor(min(6, os.cpu_count() or 1)) as ex:
        for r in ex.map(analyse, [(sys.argv[1], f) for f in sys.argv[2:]]):
            w = r.get('wave')
            print(f"\n{r['name']}\n  durée {r['dur']:.1f} s (vidéo {r['video']:.1f}), tempo estimé {r['tempo']:.1f}")
            if w: print(f"  même enregistrement : {w[0]}/{w[1]} fenêtres au même décalage {w[2]:.3f} s (corrélation {w[3]:.2f})")
            print(f"  harmonie {r['chroma']:.3f} (hasard {r['noise']:.3f}), tonalité {r['key']:+d} demi-tons, parties en place [{r['parts']}]")
            print(f"  sync.txt : {r['offset']:.3f} {r['speed']:.5f}  -> l'image couvre le son de {-r['offset']/r['speed']:.1f} s à {(r['video']-r['offset'])/r['speed']:.1f} s", flush=True)
