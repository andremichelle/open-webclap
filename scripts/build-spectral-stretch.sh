#!/usr/bin/env bash
# Build the Spectral Stretch WebCLAP bundle into build/spectral-stretch/web/spectral-stretch.wclap. Needs
# Emscripten (emsdk) and the deps from fetch-deps.py.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build/spectral-stretch"
WEB="$BUILD/web"
BUNDLE="$WEB/spectral-stretch.wclap"

if ! command -v emcmake >/dev/null 2>&1; then
    for env in "${EMSDK:-}/emsdk_env.sh" "$HOME/emsdk/emsdk_env.sh" "$HOME/Development/emsdk/emsdk_env.sh"; do
        if [ -f "$env" ]; then source "$env" >/dev/null 2>&1; break; fi
    done
fi

python3 "$ROOT/scripts/fetch-deps.py"

emcmake cmake -S "$ROOT/ports/spectral-stretch" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DKIT_ROOT="$ROOT" "$@"
cmake --build "$BUILD" -j "$(sysctl -n hw.ncpu 2>/dev/null || nproc)"

# The bundle's page (ui/): the window, the device panel, openDAW's panel controls and the kit's worker
mkdir -p "$BUNDLE/ui"
cp "$ROOT/modules/juce_webclap/js/"*.js "$BUNDLE/ui/"
cp "$ROOT/ports/spectral-stretch/ui/index.html" "$ROOT/ports/spectral-stretch/ui/panel.html" "$BUNDLE/ui/"
cp -R "$ROOT/ports/spectral-stretch/ui/opendaw-page" "$BUNDLE/ui/"

# License and notices (LICENSE, NOTICES.md, licenses/)
source "$ROOT/scripts/bundle-license.sh"
bundle_license "$BUNDLE" "$ROOT/ports/spectral-stretch/NOTICES.md.in" \
    "$ROOT/external/fonts/DejaVu-LICENSE" DejaVu.txt \
    "${JUCE_CORE_LICENSES[@]}" "${JUCE_GRAPHICS_LICENSES[@]}"

# The archive hosts import (openDAW: Import WebCLAP...)
python3 "$ROOT/scripts/pack-wclap.py" "$BUNDLE" "$BUILD/spectral-stretch.wclap.tar.gz"
echo "Built $BUNDLE — try it in the test host: python3 $ROOT/scripts/serve.py $ROOT, then"
echo "http://127.0.0.1:8123/test-host/?bundle=/build/spectral-stretch/web/spectral-stretch.wclap"
