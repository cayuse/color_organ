#!/bin/sh
# Poll the device's /status every 2 s and append one CSV line per sample, so a
# listening session can be inspected afterwards. Usage:
#     sh tools/playlog.sh [host] [minutes] [outfile]
# Columns: time, uptime_s, frames, loop_max_ms, heap_min_free, edges e0..e4 (Hz),
#          per band b0..b3: out (0..1), gated (0/1), val (log energy), sigma
# Optional: JUKEBOX_URL (a guest API base, .../api/v1/guest/<id>) and
# JUKEBOX_PASSWORD add a "song" column with what was playing at each sample.
host="${1:-192.168.17.128}"
minutes="${2:-15}"
out="${3:-build/playlog_$(date +%Y%m%d_%H%M%S).csv}"
end=$(( $(date +%s) + minutes * 60 ))
echo "time,uptime_s,frames,loop_max_ms,heap_min_free,e0,e1,e2,e3,e4,b0_out,b0_gated,b0_val,b0_sigma,b1_out,b1_gated,b1_val,b1_sigma,b2_out,b2_gated,b2_val,b2_sigma,b3_out,b3_gated,b3_val,b3_sigma,song" > "$out"
song=""
n=0
while [ "$(date +%s)" -lt "$end" ]; do
  if [ -n "${JUKEBOX_URL:-}" ] && [ $((n % 5)) -eq 0 ]; then   # every 10 s
    song=$(curl -sS -m 3 "$JUKEBOX_URL/current_song?password=${JUKEBOX_PASSWORD:-}" 2>/dev/null | python3 -c '
import json, sys
try:
    j = json.load(sys.stdin)["song"]; print((j["artist"] + " - " + j["title"]).replace(",", ";"))
except Exception:
    print("")
')
  fi
  n=$((n + 1))
  SONG="$song"
  export SONG
  curl -sS -m 3 "http://$host/status?peek=1" 2>/dev/null | python3 -c '
import json, sys, time, os
try:
    j = json.load(sys.stdin)
except Exception:
    print(time.strftime("%H:%M:%S") + ",unreachable"); sys.exit(0)
row = [time.strftime("%H:%M:%S"), j["uptime_s"], j["frames"], j["loop_max_ms"], j["heap_min_free"]] + [int(x) for x in j["edges_hz"]]
for b in j["bands"]:
    row += ["%.2f" % b["out"], 1 if b["gated"] else 0, "%.4f" % b["val"], "%.4f" % b["sigma"]]
row.append(os.environ.get("SONG", ""))
print(",".join(str(x) for x in row))
' >> "$out" || echo "$(date +%H:%M:%S),unreachable" >> "$out"
  sleep 2
done
echo "done: $out ($(wc -l < "$out") lines)"
