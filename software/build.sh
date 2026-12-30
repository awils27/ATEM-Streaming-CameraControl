#!/bin/bash
# Build both reference programs with MSYS2 (UCRT64) GCC. Run from Git Bash or MSYS2:
#   MSYS2=/c/msys64 FFMPEG=/c/path/to/ffmpeg/prefix ./build.sh
# FFMPEG must hold include/ and lib/pkgconfig/ from a static FFmpeg build with
# libx264. The DeckLink SDK goes in ../3rdParty.
set -e
cd "$(dirname "$0")"
MSYS2=${MSYS2:-$HOME/ffmpeg-build/msys64}
FFMPEG=${FFMPEG:-$HOME/ffmpeg-build/out}
SDK=${SDK:-$(ls -d ../3rdParty/desktopvideo-sdk/*/Win/include | tail -1)}
export PATH="$MSYS2/ucrt64/bin:$PATH"
finish() { for j in $(jobs -p); do wait "$j"; done; }     # stop if any job failed
win() { cygpath -m "$1"; }
mkdir -p build

if [ ! -f build/DeckLinkAPI.h ]; then           # turn the SDK's IDL into a C++ header
    cp "$SDK"/*.idl "$SDK"/*.h build/
    sed -i 's/\bbool\*/BOOL*/' build/*.idl       # widl does not know bool
    (cd build && widl -m64 -I. -I"$(win "$MSYS2/ucrt64/include")" -h -o DeckLinkAPI.h DeckLinkAPI.idl &&
                 widl -m64 -I. -I"$(win "$MSYS2/ucrt64/include")" -u -o DeckLinkAPI_i.c DeckLinkAPI.idl)
fi

export PKG_CONFIG_PATH="$(win "$FFMPEG/lib/pkgconfig")"
LIBS="$(pkgconf --static --libs libavformat libavcodec libswscale libswresample libavutil)"
FLAGS="-std=gnu++17 -O2 -Wall -Wno-parentheses -Wno-unknown-pragmas -Ibuild -I$(win "$FFMPEG/include")"

for f in common/*.cpp; do g++ $FLAGS -c "$f" -o "build/$(basename "$f" .cpp).o" & done
gcc -Ibuild -c build/DeckLinkAPI_i.c -o build/decklink_ids.o &
for p in streaming_bridge web_presenter; do g++ $FLAGS -c $p/main.cpp -o build/$p.o & done
g++ $FLAGS -c tests/protocol_test.cpp -o build/protocol_test.o &
finish

COMMON="build/srt_link.o build/return_stream.o"
SDI="build/sdi_decklink.o build/sdi_simulated.o build/decklink_ids.o"
SYSTEM="-lws2_32 -lole32 -loleaut32 -luuid"
g++ -static build/protocol_test.o build/return_stream.o -o build/protocol_test.exe
for p in streaming_bridge web_presenter; do
    g++ -static build/$p.o $COMMON $SDI $LIBS ${EXTRA_LIBS:--lmpg123 -lshlwapi} $SYSTEM -o build/$p.exe &
done
finish
build/protocol_test.exe && ls -l build/*.exe
