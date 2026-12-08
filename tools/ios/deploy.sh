#!/bin/bash
# Install the built app and push args.txt (+ spirv with --spirv) to the connected phone.
#   tools/ios/deploy.sh [--spirv]
set -e
R="$(cd "$(dirname "$0")/../.." && pwd)"
D=${DEVICE:-00008110-00145D001E38801E}
cp() { xcrun devicectl device copy to --device $D --domain-type appDataContainer --domain-identifier com.nakas.gtav \
         --source "$1" --destination "$2" >/dev/null; }
"$R/tools/ios/make_app.sh" --install | grep -E "app:|installed"
cp "$R/tools/ios/args.txt" Documents/args.txt && echo "args pushed"
if [ "${1:-}" = "--spirv" ]; then
  for dir in spirv_metal spirv; do
    if [ -d "$R/build/ios/$dir" ]; then
      cp "$R/build/ios/$dir" "Documents/$dir"
      echo "$dir pushed"
    fi
  done
fi
