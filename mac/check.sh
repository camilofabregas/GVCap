#!/bin/sh
# Checks an AVI recorded with GVCap and writes a text summary plus three frames to look at.
#   ./check.sh ~/Movies/GVCap/VHS_XXXX_raw.avi
[ -f "$1" ] || { echo "Usage: ./check.sh FILE.avi"; exit 1; }
F="$1"; OUT="${F%.avi}_check"; mkdir -p "$OUT"
{
echo "== file"; ls -l "$F"
echo "== streams"; ffprobe -v error -show_entries format=duration,bit_rate:stream=index,codec_name,codec_tag_string,width,height,pix_fmt,r_frame_rate,nb_frames,sample_rate,channels -of default=nw=1 "$F"
echo "== full decode (no lines below = no errors)"; ffmpeg -v error -xerror -i "$F" -map 0 -f null - 2>&1 | tail -5; echo "exit code: $?"
echo "== video packets"; ffprobe -v error -select_streams v -show_entries packet=size -of csv=p=0 "$F" | awk '{n++; s+=$1; if($1==0)z++; if(min==""||$1<min)min=$1; if($1>max)max=$1} END{print "packets="n" empty="z+0" min="min" max="max" avg="int(s/n)}'
echo "== interlacing (idet, first 60 s)"; ffmpeg -v info -t 60 -i "$F" -an -vf idet -f null - 2>&1 | grep "Multi frame"
echo "== luma levels (signalstats, first 60 s, active area)"; ffmpeg -v error -t 60 -i "$F" -an -vf "crop=680:440:20:16,signalstats,metadata=print:file=-" -f null - 2>/dev/null | awk -F= '/YMIN/{a+=$2;n++; if(mn==""||$2<mn)mn=$2} /YMAX/{b+=$2; if($2>mx)mx=$2} /YAVG/{c+=$2} END{if(n)print "frames="n" YMIN avg="a/n" (min "mn")  YMAX avg="b/n" (max "mx")  YAVG avg="c/n}'
echo "== audio"; ffmpeg -v info -i "$F" -vn -af "astats=measure_perchannel=none:measure_overall=Peak_level+RMS_level+Number_of_samples" -f null - 2>&1 | grep -E "Peak level|RMS level|Number of samples"
} > "$OUT/summary.txt" 2>&1
D=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$F" | cut -d. -f1)
for p in 10 50 90; do ffmpeg -v error -y -ss $((D * p / 100)) -i "$F" -frames:v 1 "$OUT/frame_$p.png"; done
cat "$OUT/summary.txt"; echo; echo "Saved to: $OUT  (summary.txt and three images)"
