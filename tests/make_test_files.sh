#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Generate synthetic test files (no music needed) with ffmpeg into DIR:
#   opus-stereo.opus   60 s of a two-tone signal with noise, tagged
#   opus-5.1-tones.opus one tone per channel (FL 200, FR 300, C 400, LFE 50, BL 600, BR 700 Hz)
#   wma-stereo.wma     WMA v2 of the same stereo signal
#   opus-mono.opus
#   opus-7.1-tones.opus as 5.1-tones, plus SL 800, SR 900 Hz
# and, when their encoders are installed:
#   mpc-sv8.mpc        Musepack (mpcenc, from musepack-tools)
#   dsd64/128/256-stereo.wv, dsd128-5.1.wv   WavPack DSD (wavpack, a C compiler), made from
#                      sigma-delta modulated tones by tests/dsd_gen.c
#   opus-voice.opus    8 kbit/s speech mode
#   wma-packed.wma     WMA v2 with 12 frames per packet (tests/wma_gen.c), silent
# FFmpeg can't create WMA Pro or WMA Lossless; FFmpeg's public sample archive has such files
# (https://samples.ffmpeg.org/A-codecs/WMA9/wmapro/, .../A-codecs/lossless/luckynight.wma).
set -eu
DIR=${1:?usage: make_test_files.sh DIR}
mkdir -p "$DIR"
SIG='sine=f=440:d=60,aformat=channel_layouts=mono[a];sine=f=660:d=60,aformat=channel_layouts=mono[b];anoisesrc=d=60:a=0.05,aformat=channel_layouts=mono[n];[a][n]amix=inputs=2[l];[b][l]join=inputs=2:channel_layout=stereo'
M='-metadata title=Test -metadata artist=audio-format-vfs -metadata album=Tests -metadata track=1'
ffmpeg -nostdin -v error -y -filter_complex "$SIG" $M -c:a libopus -b:a 160k "$DIR/opus-stereo.opus"
ffmpeg -nostdin -v error -y -filter_complex "$SIG" $M -ar 44100 -c:a wmav2 -b:a 192k "$DIR/wma-stereo.wma"
ffmpeg -nostdin -v error -y -f lavfi -i "sine=f=200:d=10" -f lavfi -i "sine=f=300:d=10" -f lavfi -i "sine=f=400:d=10" \
  -f lavfi -i "sine=f=50:d=10" -f lavfi -i "sine=f=600:d=10" -f lavfi -i "sine=f=700:d=10" \
  -filter_complex "[0][1][2][3][4][5]join=inputs=6:channel_layout=5.1:map=0.0-FL|1.0-FR|2.0-FC|3.0-LFE|4.0-BL|5.0-BR" \
  -metadata title=Channel_order -c:a libopus -b:a 384k "$DIR/opus-5.1-tones.opus"
ffmpeg -nostdin -v error -y -f lavfi -i "sine=f=440:d=10" -c:a libopus -b:a 64k "$DIR/opus-mono.opus"
ffmpeg -nostdin -v error -y -filter_complex "$(c=0; for f in 200 300 400 50 600 700 800 900; do printf 'sine=f=%d:d=10[s%d];' $f $c; c=$((c + 1)); done)[s0][s1][s2][s3][s4][s5][s6][s7]join=inputs=8:channel_layout=7.1:map=0.0-FL|1.0-FR|2.0-FC|3.0-LFE|4.0-BL|5.0-BR|6.0-SL|7.0-SR" \
  -c:a libopus -b:a 448k "$DIR/opus-7.1-tones.opus"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
ffmpeg -nostdin -v error -y -f lavfi -i "sine=f=300:d=20,tremolo=f=5" -ac 1 -c:a libopus -b:a 8k -application voip "$DIR/opus-voice.opus"
if command -v cc >/dev/null && pkg-config --exists libavformat; then
  # WMA as Microsoft's encoder writes it: many frames in one packet (FFmpeg's encoder writes one)
  cc -O2 -o "$TMP/wma_gen" "$(dirname "$0")/wma_gen.c" $(pkg-config --cflags --libs libavformat libavcodec libavutil)
  "$TMP/wma_gen" "$DIR/wma-packed.wma"
fi
if command -v mpcenc >/dev/null; then
  ffmpeg -nostdin -v error -y -filter_complex "$SIG" -t 20 -ar 44100 -c:a pcm_s16le "$TMP/s.wav"
  mpcenc --silent "$TMP/s.wav" "$DIR/mpc-sv8.mpc" || { echo "mpcenc failed: no Musepack file"; rm -f "$DIR/mpc-sv8.mpc"; }
else echo "mpcenc not installed: no Musepack file"; fi
if command -v wavpack >/dev/null && command -v cc >/dev/null; then
  cc -O2 -o "$TMP/dsd_gen" "$(dirname "$0")/dsd_gen.c" -lm
  for spec in "dsd64-stereo 1 2 2 8" "dsd128-stereo 2 2 2 6" "dsd256-stereo 4 2 2 4" "dsd128-5.1 2 7 6 4"; do
    set -- $spec
    "$TMP/dsd_gen" "$TMP/$1.dsf" $2 $3 $4 $5
    wavpack -q -y "$TMP/$1.dsf" -o "$DIR/$1.wv"
  done
else echo "wavpack or a C compiler not installed: no WavPack DSD files"; fi
ls -l "$DIR"
