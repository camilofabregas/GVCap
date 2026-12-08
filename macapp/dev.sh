#!/bin/sh
# Development loop: while this script runs, Claude can request a build or a screenshot of the UI by leaving
# a request in the _dev folder. It only ever does these two things:
#   build     -> runs ./build.sh and saves the output to _dev/build.log
#   snapshot  -> opens the app in demo mode for a few seconds, saves _dev/ui.png and closes it
# It runs no other command. To stop: Ctrl+C.
cd "$(dirname "$0")"
mkdir -p _dev
rm -f _dev/request _dev/done
echo "Waiting for requests in $(pwd)/_dev  (Ctrl+C to stop)"
while true; do
  if [ -f _dev/request ]; then
    req="$(head -c 40 _dev/request | tr -d '\n\r ')"
    rm -f _dev/request _dev/done
    case "$req" in
      build)
        echo "[$(date +%H:%M:%S)] build"; sh ./build.sh > _dev/build.log 2>&1; echo "$?" > _dev/done ;;
      snapshot|snapshot-rec)
        echo "[$(date +%H:%M:%S)] $req"; rm -f _dev/ui.png
        extra=""; [ "$req" = "snapshot-rec" ] && extra="--record"
        ./GVCap.app/Contents/MacOS/GVCap --demo --snapshot "$(pwd)/_dev/ui.png" $extra > _dev/run.log 2>&1; echo "$?" > _dev/done ;;
      *) echo "unknown request: $req"; echo "99" > _dev/done ;;
    esac
  fi
  sleep 1
done
