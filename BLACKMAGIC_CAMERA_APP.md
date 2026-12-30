# Blackmagic Camera app streaming to an ATEM Streaming Bridge

Tested 30 December 2026 on an isolated network. iPhone 11, Blackmagic Camera app 3.6.000065, bridge firmware 9.7.1.

For how tally, camera control and talkback work with other encoders, see [FINDINGS.md](FINDINGS.md).

## Summary

**The app does not work directly over SRT, and sending its video locks up the bridge.** We found two separate video problems:

1. The app marks every frame as a point where decoding can start. This locks up the bridge until it is restarted. Correcting the marker fixes it.
2. With the marker corrected, the bridge decodes the video but shows rainbow colours. The same video decodes without errors on a PC. Re-encoding it on the PC gives clean colours on the bridge.

**The app works live with our [software bridge](software/README.md)**, which decodes the same stream correctly.
**The app does not ask for tally, camera control or talkback**, so the bridge sends none. If a relay asks on the app's behalf, the bridge does send tally and camera control, and the phone receives them, but the app showed no reaction to tally or iris.

**RTMP has not been investigated yet.** It is reported to freeze after about 5 seconds and leave the bridge needing a restart.

## Status

| | Result |
|---|---|
| SRT direct to the bridge | Connects, never shows a picture, and the bridge needs a restart |
| SRT with the marker corrected by the relay | Decodes without freezing, but with rainbow colours |
| SRT into our [software bridge](software/README.md) | **Works live and plays smoothly**, with no re-encoding |
| SRT re-encoded on the PC | **Clean**, in test clips and live from the phone |
| Tally and camera control sent towards the phone | Yes, if the relay adds the feature list |
| App reacts to tally | **No visible reaction** |
| App reacts to camera control | **No visible reaction** to iris or black level. Gain not proven, see below |
| Talkback | Not tried |
| RTMP | Not investigated |

## What the app sends over SRT

| | Camera app | ATEM Mini Pro, which works |
|---|---|---|
| Video | H.264 Main, level 4.0, 1080p, 29.97 fps | H.264 Main, level 4.2, 1080p, 59.94 fps |
| Keyframes | Every 30 frames | Every 120 frames |
| Audio | AAC-LC, 48 kHz stereo | AAC-LC, 48 kHz stereo |
| Decoding start marker | **On every frame** | On keyframes only |
| Long-term reference frames | Used at the start of each keyframe group | Not used |
| Reference frames declared | 4 | 1 |
| Frame rate in the video header | Missing | Present |
| SRT latency requested | 60 ms | 38 ms and 10 ms, one for each direction |
| Stream ID and `0xBD01` feature list | **Missing** | Present |
| MPEG-TS PIDs (PMT, video, audio) | `0x20`, `0x41`, `0x42` | `0x1000`, `0x101`, `0x100` |

The app already uses Main profile. An OBS stream to this bridge also had to use Main rather than High, but that is not what is wrong here.

## Problem 1: the bridge locks up

The marker is the MPEG-TS `random_access_indicator`. It tells a decoder that it can start at that frame, so it belongs on keyframes. In a 3-second sample the app set it on all 87 frames, of which 3 were keyframes.

Recorded streams were replayed to the bridge to isolate the cause:

| Replayed to the bridge | Result |
|---|---|
| Mini Pro recording | Plays, and the bridge returns to Idle |
| Phone recording, unchanged | Never decodes, and the bridge locks up |
| Phone recording, marker on keyframes only | Decodes |
| Mini Pro video, marker on **every** frame | **Bridge locks up** |
| Mini Pro video, marker on **no** frames | Never decodes, but no lock-up |

The PIDs made no difference.

### How to recognise a locked-up bridge

- Its status stays on "Connected" or "Streaming" after the encoder has gone.
- It drops any encoder that sends video, usually within 0.2 seconds, including ones that normally work.
- It still answers on the network, and still sends tally to an encoder that sends no video.
- The app can show that it is on air while it is really reconnecting about five times a second.

### Lost packets can also lock it up

One phone recording had two missing packets. With the marker corrected it decoded, but the bridge stayed locked up afterwards. The same recording cut off before the gap played and closed normally. This was seen in two replays of that one recording.

The app's 60 ms SRT latency leaves little time to resend packets lost on Wi-Fi. The relay raises it to 500 ms. In the live runs checked after that, every packet arrived.

## Problem 2: rainbow colours

Each keyframe looks clean, then errors build up until a later one clears them. In a dark shot they were mostly in the bottom half of the picture. In a bright, moving shot they covered the whole frame.

The network is not the cause: no packets were missing, and the recording decodes on a PC with no errors.

These clips were all made from the same phone recording and judged by eye on the bridge's output:

| Clip | Change | Colours |
|---|---|---|
| A | Repackaged only | Rainbow |
| B | A, plus the frame rate in the video header | Rainbow |
| C | A, plus 1 reference frame and level 4.2 declared | Rainbow |
| F | A, plus different frame reference priority | Rainbow |
| G | F, plus decoder buffer of 1, 1 reference frame and a compatibility flag | Rainbow |
| D | Re-encoded with x264, 1 reference frame | **Clean** |
| E | Re-encoded with x264, 16x16 motion blocks only | **Clean** |

The long-term references were already removed from all of these clips. Removing them did not fix the colours live either.

So the trigger is in the compressed picture data, not in the headers we changed. It looks like a decoding fault in the bridge, but the exact encoding feature is unknown. It is not longer motion or smaller motion blocks, because the clean clips use more of both.

## Tally, camera control and talkback

The bridge only sends return data to an encoder that includes the right `0xBD01` flags in its SRT handshake. The app does not include them, and the bridge sent it nothing.

With the relay adding the Mini Pro's flags (`0872 080d`), the bridge sent about 60 tally messages a second plus camera control, and the relay passed them to the phone. Those flags do not ask for talkback.

**The app showed no reaction.** In a live test on the direct relay:

| Sent to the phone | Detail | App |
|---|---|---|
| Tally | 15 cuts between preview and program, with program held for up to 4.8 seconds | No indication |
| Iris (`0.2`) | 58 changes, aperture value 0.5 to 9.6 | No change |
| Lift, the black level (`8.0`) | 88 changes, -2.0 to 2.0 | No change |
| Gain (`1.13`) | No change was seen in the data, although a gain control was moved | Not tested |

The SRT acknowledgements from the phone covered all of the return data, so it arrived. The likely explanation is that the app does not read return data over SRT, which fits with it never asking for any. The test used camera 1 for camera control, and the bridge's tally data does not say which input belongs to the phone.

## Workarounds

### Software bridge

The simplest is to replace the bridge with our [software bridge](software/README.md), which decodes the app's stream as it is. It needs a DeckLink card for the SDI output. It is a reference implementation, not meant for use on air.

```
software/build/streaming_bridge --listen 192.168.0.18
```

The two below keep the real bridge. Both need the phone to stream to the PC at `srt://192.168.0.18:1935` instead of to the bridge. Run one at a time, because both use port 1935.

### Re-encode on the PC, for clean colours

```
python phone_transcode.py
```

[phone_transcode.py](phone_transcode.py) receives the phone's stream, re-encodes the video with FFmpeg and passes it to the bridge through the relay. It expects FFmpeg in the `FFMPEG` folder next to this project; use `--ffmpeg` for another location. The picture was clean live from the phone.

Tally and camera control cannot reach the phone this way, because FFmpeg does not pass return data back.

### Direct relay, for testing return data

```
python srt_tally_proxy.py relay --fix-markers --simple-refs --latency 500 --add-features 0872 080d
```

The colours will be wrong, but the bridge's tally and camera control are passed to the phone.

| Option | What it does |
|---|---|
| `--fix-markers` | Keeps the start marker on keyframes only |
| `--simple-refs` | Removes long-term references. Decoded frames are identical, and it did not fix the colours |
| `--latency 500` | Raises the SRT latency to at least 500 ms |
| `--add-features 0872 080d` | Adds a stream ID and the feature list that requests tally and camera control |
| `--full-seconds 30` | Records complete video for the first 30 seconds of each connection |

### Practical notes

- **Restarting the relay while the app is live** can leave an old app connection open that blocks new ones, and the app then says "connection failed". Close the app fully and start again.
- **The bridge needs audio.** Rebuilt test video with no audio track stayed on "Connected" with a black output. Adding audio fixed it.
- **The bridge can be rebooted over the network.** Send the block below to TCP port 9977, followed by a blank line. It was idle again about 8 seconds later. The command comes from Blackmagic's Streaming Encoder documentation. The same block also has a factory reset action, so take care with it.

```
SHUTDOWN:
Action: Reboot
```

## Still to do

- Measure the delay of the live re-encode, and check that it stays steady over a longer run.
- Repeat the gain test if it matters. The iris result suggests the app will ignore it too.
- Test RTMP: find which side stops first, and which parts of the bridge still respond. RTMP does not use the start marker, so the marker cannot be the cause there.
- Try the app's other resolution, frame rate, bitrate and codec settings, in case one avoids the colour fault.

## Recordings

These are in the `captures` folder. They contain footage of the room, so keep them private.

| File | Contents |
|---|---|
| `tally-20261230-131228.pcap` | The app's original SRT stream, which locks up the bridge |
| `tally-20261230-134553.pcap` | Tally, iris and black level changes sent to the phone, with no reaction |
| `tally-20261230-133529.pcap` | Bright shot used for the test clips, recorded after the marker, long-term reference and latency changes |
