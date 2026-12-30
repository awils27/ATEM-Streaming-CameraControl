# ATEM Streaming Bridge tally research

How a Blackmagic **ATEM Streaming Bridge** sends tally, camera control and talkback back to a remote encoder, with Python tools to record and decode it, and a C++ reference implementation of both ends.

This is independent research from testing on real hardware. It is not affiliated with or supported by Blackmagic Design.

## What we found

- **Return data shares the video's SRT connection.** The bridge sends an unencrypted MPEG-TS stream containing Blackmagic's SDI tally and camera control data.
- **The encoder has to ask for it.** Without the right `0xBD01` feature flags in the SRT handshake, the bridge accepts the connection but sends nothing back.
- **You can control a camera without an ATEM or a bridge.** A Web Presenter HD streaming to a PC accepted tally, iris and gain made by a script, and the camera responded.
- **Both ends can be replaced with software.** Our reference Streaming Bridge and Web Presenter each worked in place of the real one, with tally, iris and gain reaching a real camera.
- **The Blackmagic Camera phone app can lock up the bridge** over SRT. Our software bridge plays the same stream correctly, and re-encoding it on a PC works with the real bridge. The app shows no reaction to tally or iris.

| Document | Contents |
|---|---|
| [FINDINGS.md](FINDINGS.md) | The protocol, camera control, talkback, HDMI tally, the ATEM Mini Pro, and full tool instructions |
| [BLACKMAGIC_CAMERA_APP.md](BLACKMAGIC_CAMERA_APP.md) | The phone app's problems, their causes and the workarounds |
| [software/README.md](software/README.md) | The C++ reference implementation: how to build it, run it and find your way around |

## Tools

| Script | Use it to |
|---|---|
| [srt_tally_proxy.py](srt_tally_proxy.py) | Sit between an encoder and a real bridge, record the traffic, and decode tally and camera control |
| [bridge_standin.py](bridge_standin.py) | Take the place of a bridge and send your own tally, iris, gain and talkback |
| [bridge_probe.py](bridge_probe.py) | Connect to a real bridge and see what it returns for different feature flags |
| [phone_transcode.py](phone_transcode.py) | Re-encode the Blackmagic Camera app's stream live so the bridge can show it |

[simple_refs.py](simple_refs.py) is a helper for the relay's `--simple-refs` option.

## Reference implementation

The [software](software/README.md) folder has two small C++ programs, a software Streaming Bridge and a software Web Presenter, with SDI in and out through a DeckLink card. They are there to show how the protocol works, not to be used on air.

## Requirements

For the Python scripts:

- Python 3, with no extra packages. Tested with 3.14.3 on Windows 11
- FFmpeg with SRT and libx264, for `phone_transcode.py` only
- A PC on the same network as the encoder and the bridge, with UDP port 1935 allowed through its firewall

The C++ programs have their own [build requirements](software/README.md#build).

## Quick start

The scripts default to the addresses of our test network: PC `192.168.0.18` and bridge `192.168.0.32`. Replace the addresses below with yours.

Only one script can listen on port 1935 at a time. Press Ctrl+C to stop any of them.

### Record a real bridge

```
python srt_tally_proxy.py --bridge 192.168.0.32 relay --listen 192.168.0.18
```

Point the encoder at `srt://<PC address>:1935`, start the stream and make some cuts. Then decode the recording:

```
python srt_tally_proxy.py --bridge 192.168.0.32 report captures/<file>.pcap
```

### Control a camera without a bridge

```
python bridge_standin.py --listen 192.168.0.18
```

Set the Web Presenter to `Custom URL H.264` with `srt://<PC address>:1935` and start its stream. Then type commands such as `1 program`, `1 iris 5.6`, `all preview` or `quit`. The camera needs to be fed from the Web Presenter's SDI Monitor Out.

### Use the Blackmagic Camera app

```
python phone_transcode.py --listen 192.168.0.18 --bridge 192.168.0.32 --ffmpeg C:\path\to\ffmpeg.exe
```

Stream from the app to `srt://<PC address>:1935`.

## Before you use this

- **Use a test system, not a live production.** Some streams lock up the bridge until it is restarted, and the stand-in changes settings on real cameras.
- **Keep recordings private.** They can contain your stream key and your video.
- **Put your encoder's settings back afterwards.** The scripts do not do this for you.

## Tested with

| Device | Version |
|---|---|
| ATEM Streaming Bridge | 9.7.1 |
| Blackmagic Web Presenter HD | 4.2.3 |
| ATEM Mini Pro | 10.3 |
| ATEM 2 M/E Constellation HD | not recorded |
| Blackmagic Micro Studio Camera 4K G2 | not recorded |
| Blackmagic Camera app on iPhone 11 | 3.6.000065 |
| UltraStudio HD Mini, for the C++ programs | Desktop Video 16.6 |

Other models and firmware versions may behave differently.

## Not finished

- RTMP from the Blackmagic Camera app, which is reported to freeze the bridge after about 5 seconds
- Hearing talkback at a camera. The data is sent, but nobody has checked the sound there
- Whether a camera starts recording when told to by the stand-in

Each document has its own full list of open questions.
