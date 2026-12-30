# Reference implementation: software Streaming Bridge and Web Presenter

> **This is a reference implementation, not a finished product.** It is meant to be read, tested and built on, not used on air.

Two small C++ programs that show how tally, camera control and talkback travel between an ATEM Streaming Bridge and a Web Presenter HD.

| Program | Takes the place of | SDI in | SDI out |
|---|---|---|---|
| `streaming_bridge` | ATEM Streaming Bridge | Switcher program, with its tally and camera control | Decoded video from the encoder |
| `web_presenter` | Web Presenter HD | Camera | The camera's picture, with tally, camera control and talkback added |

Each works with the other one or with real Blackmagic hardware at the far end. The protocol itself is explained in [FINDINGS.md](../FINDINGS.md).

## Where to look

| File | What it shows |
|---|---|
| [common/srt_link.cpp](common/srt_link.cpp) | SRT handshake with Blackmagic's `0xBD01` feature list, and resending lost packets |
| [common/return_stream.cpp](common/return_stream.cpp) | The return data format: packing and unpacking tally, camera control and talkback |
| [common/sdi_decklink.cpp](common/sdi_decklink.cpp) | Reading and writing ancillary data on SDI lines 15 and 16 with a DeckLink card |
| [streaming_bridge/main.cpp](streaming_bridge/main.cpp) | How the bridge fits together |
| [web_presenter/main.cpp](web_presenter/main.cpp) | How the encoder fits together |
| [tests/protocol_test.cpp](tests/protocol_test.cpp) | Checks our packets against ones captured from a real bridge |

## Build

You need Windows, and:

- MSYS2 with the UCRT64 GCC tools
- A static FFmpeg build with libx264, including its headers and libraries
- The [Blackmagic DeckLink SDK](https://www.blackmagicdesign.com/developer/) (16.6 used here), unpacked in `3rdParty/desktopvideo-sdk` at the top of this repository
- Desktop Video **16.6 or newer**. With 16.0, 1080p capture failed on our UltraStudio HD Mini

From Git Bash:

```
MSYS2=/c/msys64 FFMPEG=/c/path/to/ffmpeg ./build.sh
```

The programs are written to `build`. The script also runs the protocol test. The SDK is not included here, and `build` contains files made from it, so neither belongs in Git.

## Run

**Try both with no hardware**, in two terminals:

```
build/streaming_bridge --listen 127.0.0.1 --simulate
build/web_presenter --bridge 127.0.0.1 --simulate
```

**Software bridge with a real encoder.** Point the encoder at `srt://<this PC>:1935`:

```
build/streaming_bridge --listen <this PC's address>
```

**Software Web Presenter with a real bridge:**

```
build/web_presenter --bridge <bridge address>
```

Use `--mode` if your SDI is not 1080p59.94, and `--help` for the other options. `--loop-test` checks the SDI side with one card and a cable from its output to its input. Each program needs a card that can capture and play at the same time.

## What has been tested

On an UltraStudio HD Mini at 1080p59.94, with runs from 15 seconds to a few minutes:

| Test | Result |
|---|---|
| Both programs together, simulated | Video, tally, camera control and talkback all arrive |
| The same, with 2% of packets dropped each way | All recovered |
| Tally and camera control through a real SDI cable, both programs | Correct data on lines 15 and 16 |
| `web_presenter` to a real ATEM Streaming Bridge (9.7.1) | Bridge reports "Streaming", and returns tally and talkback |
| ATEM 2 M/E, real bridge, `web_presenter`, then a Micro Studio Camera 4K G2 | Clean picture on the bridge's output. The camera's tally light, iris and gain all follow the ATEM |
| ATEM 2 M/E into `streaming_bridge`, a real Web Presenter HD (4.2.3), then the same camera | Clean picture. Tally light, iris and gain all follow the ATEM |
| Recorded Blackmagic Camera app video into `streaming_bridge` | Clean picture and sound |
| Live Blackmagic Camera app stream (iPhone 11, SRT) into `streaming_bridge` | Works, and plays smoothly |

## Simplifications

- One encoder at a time, over SRT only, with no encryption or stream key check
- Progressive formats only, set by hand, 8-bit
- The SDI input and output clocks are not locked together. A frame is repeated or skipped now and then
- After a stall in the incoming stream, about 100 ms of extra delay can remain
- Talkback uses very simple sample rate conversion. Its data arrives, but nobody has listened to it at a camera
- `web_presenter` puts talkback on SDI channels 15 and 16. Which channels a real Web Presenter uses is unknown

## Licence

The source is covered by this repository's [GPL version 3](../LICENSE). Compiled programs combine it with your FFmpeg build and Blackmagic's SDK, so check those licences before sharing binaries.
