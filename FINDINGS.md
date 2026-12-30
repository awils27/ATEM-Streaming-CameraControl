# ATEM Streaming Bridge: tally and camera control findings

Tested 29 December 2026 on an isolated network.

## Summary

The ATEM Streaming Bridge reads tally and camera control from the SDI signal on its **SDI REF IN** and sends them to the Web Presenter **inside the same SRT connection that carries the video**. The return data is an unencrypted MPEG-TS stream containing Blackmagic's SDI control data. Tally repeats about 60 times a second; camera control is sent on change, with most settings refreshed about every 5 seconds. The Web Presenter embeds both in its **SDI Monitor Out**, where the camera reads them.

**Tally can be generated without a bridge or ATEM.** A Web Presenter streaming to [bridge_standin.py](bridge_standin.py) on a PC accepted tally made by that script, and the camera's light followed it.

## Status

| | Decoded from the bridge | Generated without a bridge |
|---|---|---|
| Tally | Yes | Yes, confirmed on the camera |
| Camera control | Yes: iris and gain confirmed | Not yet built |

## Test setup

| Device | Address | Firmware |
|---|---|---|
| Blackmagic Web Presenter HD | 192.168.0.31 | 4.2.3 |
| ATEM Streaming Bridge | 192.168.0.32 | 9.7.1 |
| PC running the scripts | 192.168.0.18 | n/a |
| ATEM M/E 2 (exact model not recorded) | n/a | not recorded |
| Blackmagic camera (model not recorded) | n/a | not recorded |

Video was 1080p59.94 at about 20 Mb/s, using the "HyperDeck Low" quality level.

```
Video:  camera -> Web Presenter -> SRT -> Bridge -> M/E 2
Return: M/E 2 program out -> Bridge SDI REF IN -> SRT return -> Web Presenter -> SDI Monitor Out -> camera
```

## How it was captured

The PC could not see traffic between the two devices, so [srt_tally_proxy.py](srt_tally_proxy.py) was placed between them:

1. The Web Presenter was set to `Custom URL H.264` with the URL `srt://192.168.0.18:1935`.
2. The relay forwarded packets unchanged to the bridge on port 1935 and recorded both directions.
3. The original settings were restored afterwards.

The camera's tally light kept working through the relay, so the Web Presenter does not need its built-in "ATEM Streaming Bridge" platform selected to receive tally.

## Protocol

### Transport

- SRT over UDP port 1935. The Web Presenter opens the connection and the bridge replies on it.
- SRT handshake version 5. The cipher field was 0 and every data packet in both directions was marked unencrypted.
- Both devices include an undocumented handshake extension, type `0xBD01` (24 bytes from the Web Presenter, 16 bytes from the bridge). Its purpose is unknown, but **tally works without it** (see [Generating tally without a bridge](#generating-tally-without-a-bridge)). The bridge's reply was identical in both captures:

```
42 4D 4F 53  01 00 01 00  0D 00 00 00  E2 00 00 00     ("BMOS" ...)
```

- The Web Presenter's SRT stream ID has the form `#!::bmd_uuid=<UUID>,bmd_name=<name>`.
- The Web Presenter asked for SRT delays of 9 ms (receive) and 37 or 38 ms (send). The bridge replied with the same values swapped.

### Container

The return data is MPEG-TS in 188-byte packets.

| PID | Content | Rate |
|---|---|---|
| `0x0000` | PAT | about 1 per second |
| `0x1000` | PMT: one stream on PID `0x100`, stream type `0x80` | about 1 per second |
| `0x0011` | SDT | about 1 per second |
| `0x0100` | Tally and camera control messages | tally about 60 per second, plus camera control |

Each message is one PES packet with stream ID `0xFD`. A tally message fits in a single TS packet padded with an adaptation field, but longer camera control messages span several and must be reassembled. Tally is sent continuously, not only when it changes.

The PAT, PMT and SDT are sent together in one SRT packet. Each is padded to 188 bytes with `FF`, and only the continuity counter (the low half of the fourth byte) changes:

```
PAT  47 40 00 10  00 00 B0 0D 00 01 C3 00 00 00 01 F0 00 B4 1F D4 90
PMT  47 50 00 10  00 02 B0 12 00 01 C1 00 00 E1 00 F0 00 80 E1 00 F0 00 01 05 EA 77
SDT  47 40 11 10  00 42 F0 16 00 01 C1 00 00 00 01 FF 00 01 FC 80 05 48 03 01 00 00 26 A1 45 B0
```

A tally TS packet starts with the bytes below, followed by 147 bytes of `FF` padding and then the PES packet. The `x` is the continuity counter. The clock value never changes.

```
47 41 00 3x  9A 10  00 00 00 00 7E 00
```

### Tally message

```
00 00 01 FD  00 17  80 80 05  21 00 01 00 01  0F 00  51 52  00 02 00 00 00 00 00 00 00 00 00
PES start    length PES flags timestamp       line   IDs    11 tally bytes
```

| Field | Value | Meaning |
|---|---|---|
| Line | `0F 00` | SDI line 15, little-endian |
| DID / SDID | `51 52` | Blackmagic SDI tally |
| Byte 0 | `00` | Always 0 in this capture |
| Bytes 1 to 10 | 4 bits per input | Inputs 1 to 20 |

In bytes 1 to 10, the low half is the odd-numbered input and the high half is the even-numbered input. Byte 1 holds inputs 1 and 2, and byte 5 holds inputs 9 and 10.

| Value | Meaning |
|---|---|
| `0` | Off |
| `1` | Program |
| `2` | Preview |
| `3` | Program and preview |

### Observed changes

| Time (s) | Tally bytes | Decoded |
|---|---|---|
| 0.0 | `00 02 00 00 00 00 00 00 00 00 00` | Input 1 preview |
| 12.4 | `00 01 00 00 00 00 00 00 00 00 00` | Input 1 program |
| 17.9 | `00 00 00 00 00 20 00 00 00 00 00` | Input 10 preview |
| 19.3 | `00 00 00 00 00 10 00 00 00 00 00` | Input 10 program |
| 23.3 | `00 03 00 00 00 00 00 00 00 00 00` | Input 1 program and preview |

This is a selection of the 11 states recorded. The use of input 10 was confirmed by the operator.

The bridge forwards tally for every input. The camera picks out its own using its ATEM camera ID.

## Camera control

Camera control uses the same PID and PES format as tally, on SDI line 16 with DID / SDID `51 53`. Messages were 12 to 252 bytes long and hold one or more commands, each padded to a multiple of 4 bytes.

The command layout and parameter names below follow Blackmagic's SDI camera control protocol, applied from prior knowledge rather than checked against its document. Iris and gain were confirmed by matching them to the operator's changes.

Iris command for camera 1:

```
01      06      00   00        00        02         80    00         6E 1E  00 00
camera  length  cmd  reserved  category  parameter  type  operation  value  padding
```

`6E 1E` is `0x1E6E`, or 7790. Type `80` values are divided by 2048, giving 3.80.

Gain command for camera 1, set to +2 dB:

```
01 05 00 00  01 0D 01 00  02 00 00 00
```

### Observed changes

| Time (s) | Camera | Setting | Values |
|---|---|---|---|
| 8.4 to 18.8 | 1 | Iris (`0.2`) | 0.5 (about f/1.2) to 11.0 (about f/45) |
| 8.4 to 22.9 | 1 | Lift, luma (`8.0`) | Changed during and just after the iris moves |
| 24.6 to 28.7 | 1 | Gain (`1.13`) | 0 to 16 dB in 2 dB steps |
| 55.0 to 57.8 | 2 | Iris (`0.2`) and lift (`8.0`) | Changed together |

Iris values are aperture values: f-number = 2^(value / 2).

The operator confirmed changing camera 2 after camera 1, so commands for other cameras are forwarded live, not only in the periodic refresh.

### Settings seen

| ID | Setting | Refreshed | Changed in test |
|---|---|---|---|
| `0.2` | Iris (aperture value) | No | Yes |
| `1.1` | Gain, older format | Yes | Yes, along with `1.13` |
| `1.2` | White balance (K) and tint | Yes | No |
| `1.5` | Exposure (microseconds) | Yes | No |
| `1.8` | Sharpening | Yes | No |
| `1.13` | Gain (dB) | Yes | Yes |
| `1.16` | ND filter | Yes | No |
| `4.4` | Colour bars | Yes | No |
| `8.0` | Lift | Yes | Yes, along with iris |
| `8.1` | Gamma | Yes | No |
| `8.2` | Gain wheel | Yes | No |
| `8.3` | Offset | Yes | No |
| `8.4` | Contrast | Yes | No |
| `8.5` | Luma mix | Yes | No |
| `8.6` | Hue and saturation | Yes | No |

### Behaviour

- **Every camera is forwarded.** The bridge sends settings for cameras 1 to 20, so the camera must pick out its own by ATEM camera ID.
- **Settings are refreshed.** The current value of 14 settings per camera is repeated about every 5.2 seconds. This includes gain, white balance, exposure, sharpening, colour bars and colour correction.
- **Iris is not refreshed.** It was only sent when it changed, so a camera that misses an iris command may stay wrong until the next change.

## Generating tally without a bridge

[bridge_standin.py](bridge_standin.py) takes the place of the bridge. It accepts the Web Presenter's SRT connection, discards the video and sends its own tally messages in the format above.

In the test, the Web Presenter streamed to the PC at about 20 Mb/s using `Custom URL H.264`. The script looped input 1 through off, program, preview and three quick program flashes. The operator confirmed the camera's tally light showed the same pattern.

- **`0xBD01` is not required.** The test was repeated with the extension left out of the reply (`--no-bmos`), and both the video connection and the tally pattern still worked. By default the script replies with it, as a real bridge does.
- The PAT, PMT and SDT are copies of the bridge's.
- The clock values in the tally packets never change on a real bridge, so the script uses the same fixed values.
- It accepts one unencrypted connection at a time.

See [Using the tools](#using-the-tools) for instructions.

## Not the tally path

- **Control port (TCP 9977):** the documented blocks do not include tally. Neither device sent updates on it during a 40-second check, but no ATEM was connected then.

## Not confirmed

- **HDMI tally:** ATEM Mini switchers send tally to cameras over HDMI CEC, but nothing found says the bridge reads it on its HDMI output. Not tested.
- **Generating camera control:** not tested. The stand-in only sends tally.
- **Changing tally or camera control in transit:** not tested.
- **Talkback:** not examined. The bridge's Talkback Channels setting was off.
- **Other camera controls:** focus, zoom, record start/stop, and changes to white balance, shutter or colour wheels were not tried.
- **Other settings:** only one video format, quality level and pair of firmware versions was tested. The message rate matches the frame rate here, but other frame rates were not checked.

## Using the tools

Both need only Python 3 (tested with 3.14.3), with no extra packages. Both listen on UDP port 1935, so run one at a time. They default to 192.168.0.18; use `--listen <PC address>` on any other PC.

### Pointing the Web Presenter at the PC

1. Note the current platform, server, quality and key, then stop the stream.
2. Set the platform to `Custom URL H.264` and the URL to `srt://<PC address>:1935`. Leave the passphrase empty.
3. Start the script, then start the stream.
4. When finished, set the platform back to `ATEM Streaming Bridge` and restart the stream. The scripts do not do this for you.

The camera's ATEM camera ID must match the input number being controlled.

### srt_tally_proxy.py: record and decode a real bridge

Sits between the Web Presenter and the bridge. Needs the bridge, and an ATEM feeding its SDI REF IN.

```
python srt_tally_proxy.py relay
python srt_tally_proxy.py --bridge <bridge address> relay --listen <PC address>
python srt_tally_proxy.py report <file>.pcap
```

- While relaying, type a label and press Enter at each change to mark the time. Type `quit` to stop.
- `report` lists tally and camera control changes with any labels. Use `--limit <number>` to show more than 200.
- For a bridge other than 192.168.0.32, also put `--bridge <address>` before `report`.
- Captures also open in Wireshark. The outgoing video is cut to its headers to save space.
- **Captures may contain the stream key, so keep them private.** They are saved to `captures` in this folder, which is synced by OneDrive, unless `relay --out <folder>` is used.

### bridge_standin.py: send tally without a bridge

Takes the place of the bridge. Needs no bridge or ATEM. The video is discarded.

```
python bridge_standin.py
python bridge_standin.py --pattern
```

- Type `1 program`, `1 preview`, `1 both` or `1 off` for inputs 1 to 20, `off` for all inputs, or `quit`.
- `--pattern` loops the test pattern on input 1, or on another input with `--input <number>`.
- `--no-bmos` leaves out the `0xBD01` reply.
- `--fps` sets how many tally messages are sent per second (default 59.94).

## References

- [Blackmagic Web Presenter manual](https://documents.blackmagicdesign.com/UserManuals/BlackmagicWebPresenterManual.pdf): tally, talkback and camera control with the ATEM Streaming Bridge
- [Blackmagic Streaming manual](https://documents.blackmagicdesign.com/UserManuals/BlackmagicStreamingManual.pdf): wiring diagram and control protocol
- [ATEM Streaming Bridge specifications](https://www.bax-shop.be/downloads/products/9000-0158-0841/atem-streaming-bridge-techspecs.pdf): connectors and streaming protocols
- [Reverse engineering the BMD camera HDMI control](https://blog.brixit.nl/reverse-engineering-the-bmd-camera-hdmi-control/): tally over HDMI CEC
