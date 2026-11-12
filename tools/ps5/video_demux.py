#!/usr/bin/env python3
"""MKW_VIDEO's stream (mkwr/runtime/gfx/vk/diag/vk_video.c, D-078) to an mp4: H.264 at the stream's frame rate, AAC
audio when the stream has it. Ticks the console skipped (a present took longer than a tick, or the ring was full)
repeat the frame before, so the video keeps real time; audio gaps become silence.
    tools/ps5/video_demux.py STREAM OUT.mp4 [--audio-offset-ms N] [--crf 18]
Files only (no sockets): runs on this Mac despite the Local Network block on Python."""
import argparse, os, struct, subprocess, sys, tempfile

FFMPEG = "/opt/homebrew/bin/ffmpeg" if os.path.exists("/opt/homebrew/bin/ffmpeg") else "ffmpeg"


def read_stream(path):
    data = open(path, "rb").read()
    if len(data) < 32 or data[:4] != b"MKWV":
        sys.exit(f"{path}: not an MKW_VIDEO stream ({len(data)} bytes)")
    _, ver, w, h, fps, arate, ach, _ = struct.unpack_from("<4sIIIIIII", data, 0)
    if ver != 1:
        sys.exit(f"{path}: stream version {ver}, want 1")
    frames, grains, astart, end = {}, [], None, None
    off = 32
    while off + 16 <= len(data):
        typ, n, stamp = struct.unpack_from("<IIQ", data, off)
        if off + 16 + n > len(data):
            print(f"note: the stream stops inside a packet at byte {off}: the console stopped early")
            break
        body = data[off + 16 : off + 16 + n]
        off += 16 + n
        if typ == 1:
            frames[stamp] = body
        elif typ == 2:
            grains.append((stamp, body))
        elif typ == 3:
            astart = struct.unpack("<q", struct.pack("<Q", stamp))[0]
        elif typ == 4:
            end = body.decode("utf-8", "replace")
        else:
            sys.exit(f"{path}: unknown packet type {typ} at byte {off - 16 - n}")
    return dict(w=w, h=h, fps=fps, arate=arate, ach=ach, frames=frames, grains=grains, astart=astart, end=end)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("stream")
    ap.add_argument("out")
    ap.add_argument("--audio-offset-ms", type=float, default=0.0, help="positive: the sound later")
    ap.add_argument("--crf", type=int, default=18)
    a = ap.parse_args()
    s = read_stream(a.stream)
    if not s["frames"]:
        sys.exit("no video frames in the stream")
    ticks = sorted(s["frames"])
    first, last = ticks[0], ticks[-1]
    span = last - first + 1
    print(f"{s['w']}x{s['h']} at {s['fps']} fps: {len(ticks)} frames over {span} ticks "
          f"({span - len(ticks)} repeated), {span / s['fps']:.1f} s")
    if s["end"]:
        print("console:", s["end"])
    with tempfile.TemporaryDirectory() as tmp:
        vpath = os.path.join(tmp, "v.mjpeg")
        with open(vpath, "wb") as f:
            prev = None
            for t in range(first, last + 1):
                prev = s["frames"].get(t, prev)
                f.write(prev)
        cmd = [FFMPEG, "-v", "error", "-y", "-f", "mjpeg", "-framerate", str(s["fps"]), "-i", vpath]
        if s["arate"] and s["grains"] and s["astart"] is not None:
            rate, bpf = s["arate"], 2 * s["ach"]
            # sample 0 sounds astart ns after tick 0; the video starts at tick `first`
            delay = s["astart"] / 1e9 - first / s["fps"] + a.audio_offset_ms / 1000.0
            nsamp = max(st + len(b) // bpf for st, b in s["grains"])
            pcm = bytearray(nsamp * bpf)
            for st, b in s["grains"]:
                pcm[st * bpf : st * bpf + len(b)] = b
            shift = int(round(delay * rate))
            pcm = bytes(shift * bpf) + pcm if shift >= 0 else pcm[-shift * bpf :]
            want = int(span * rate / s["fps"]) * bpf   # as long as the video: silence after, or cut
            pcm = pcm[:want] + bytes(max(0, want - len(pcm)))
            apath = os.path.join(tmp, "a.raw")
            open(apath, "wb").write(pcm)
            print(f"audio: {nsamp / rate:.1f} s, starts {delay * 1000:+.0f} ms from the first frame")
            cmd += ["-f", "s16le", "-ar", str(rate), "-ac", str(s["ach"]), "-i", apath, "-c:a", "aac", "-b:a", "192k"]
        cmd += ["-c:v", "libx264", "-preset", "medium", "-crf", str(a.crf), "-pix_fmt", "yuv420p",
                "-vf", "scale=out_range=tv", "-movflags", "+faststart", a.out]
        subprocess.run(cmd, check=True)
    print(f"wrote {a.out} ({os.path.getsize(a.out) / 1048576:.1f} MB)")


if __name__ == "__main__":
    main()
