#!/usr/bin/env bash
# Converts a video for the board's demo player (Firmware/main/VideoPlayer.cpp):
#   make_demo.sh <video> <output folder> [audio file] [audio offset in s]
# - video.avi: MJPEG 640x480 rotated for the 480x800 portrait panel (decoded straight into its frame buffer),
#   full range, 4:2:0 (the S31 JPEG engine cannot turn a grey JPEG into RGB565), at the source's frame rate.
# - audio.flac: sound track of the video, or the audio file given (a CD / FLAC version). Offset > 0: the audio file
#   starts that much later than the video; < 0: its first seconds are cut.
# Copy the folder's content to "Demos/Bad Apple" on the µSD card.
set -euo pipefail
[ $# -ge 2 ] || { sed -n '2,10p' "$0"; exit 1; }
video=$1; out=$2; audio=${3:-$1}; offset=${4:-0}
mkdir -p "$out"
ffmpeg -v error -y -i "$video" -an \
    -vf "scale=640:480:force_original_aspect_ratio=decrease:flags=lanczos:out_range=full,pad=640:480:-1:-1,transpose=clock_flip,format=yuvj420p" \
    -c:v mjpeg -qmin 1 -q:v 1 "$out/video.avi" &
pid=$!
# 24 bits: a lossy source (AAC, Opus) is not rounded to 16 bits again; a 16-bit source stays exact
if [ "$offset" = 0 ]; then filter=anull
elif [[ $offset == -* ]]; then filter="atrim=start=${offset#-},asetpts=PTS-STARTPTS"
else filter="adelay=$(awk "BEGIN{printf \"%d\", $offset*1000}"):all=1"; fi
ffmpeg -v error -y -i "$audio" -vn -map_metadata -1 -metadata title="$(basename "$out")" \
    -af "$filter" -c:a flac -sample_fmt s32 -bits_per_raw_sample 24 "$out/audio.flac"
wait $pid
ls -l "$out"
