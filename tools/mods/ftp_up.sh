#!/bin/bash
# Upload a prepared module to the Vita over VitaShell's FTP server (SELECT in VitaShell).
# Usage: ftp_up.sh <vita ip> <prepared module dir> [<module name>]
# The name defaults to the folder name; files go to ux0:data/warband/patch/Modules/<name>/.
# Files already there with the same size are skipped. When the Vita drops off (sleep, Wi-Fi),
# the script waits for port 1337 and goes on; up to 200 rounds. Needs curl.
set -u
[ $# -ge 2 ] || { sed -n '2,6p' "$0"; exit 2; }
IP="$1"; L="$2"; NAME="${3:-$(basename "$L")}"
R="ftp://$IP:1337/ux0:/data/warband/patch/Modules/$NAME"
cd "$L" || exit 1
up(){ timeout 3 bash -c "echo > /dev/tcp/$IP/1337" 2>/dev/null; }
for round in $(seq 1 200); do
  until up; do echo "$(date +%T) waiting for $IP:1337"; sleep 30; done
  n=0; fail=0
  while IFS= read -r -d '' f; do
    f="${f#./}"
    [ "$f" = REPORT.md ] && continue
    u="$R/$(python3 -I -c 'import sys,urllib.parse;print(urllib.parse.quote(sys.argv[1]))' "$f")"
    sz=$(stat -c %s "$f")
    rs=$(timeout 30 curl -sI --max-time 25 "$u" 2>/dev/null | tr -d '\r' | awk '/Content-Length/{print $2}')
    [ "$rs" = "$sz" ] && continue
    up || { fail=$((fail+1)); break; }
    timeout 300 curl -s --max-time 290 --ftp-create-dirs -T "$f" "$u" || fail=$((fail+1))
    n=$((n+1)); [ $((n%100)) = 0 ] && echo "$(date +%T) round $round: $n sent"
  done < <(find . -type f -print0)
  echo "$(date +%T) round $round end: sent=$n fail=$fail"
  [ $fail = 0 ] && { echo UPDONE; exit 0; }
  sleep 30
done
exit 1
