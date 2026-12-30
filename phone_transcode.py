"""Re-encode the Blackmagic Camera app's SRT stream live for an ATEM Streaming
Bridge, which shows garbled colours when it decodes the app's own H.264.

  phone app -> FFmpeg (this PC, port 1935) -> srt_tally_proxy.py relay -> bridge

  python phone_transcode.py --listen 192.168.0.18 --out captures

Tally and camera control stop at the relay recording: they do not reach the
phone, because FFmpeg does not pass return data on.
"""
import argparse, os, subprocess, sys, time

here = os.path.dirname(os.path.abspath(__file__))
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument('--listen', default='192.168.0.18', help='address the phone streams to')
ap.add_argument('--port', type=int, default=1935)
ap.add_argument('--bridge', default='192.168.0.32')
ap.add_argument('--relay-port', type=int, default=21950, help='local port between FFmpeg and the relay')
ap.add_argument('--ffmpeg', default=os.path.join(here, '..', 'FFMPEG', 'bin', 'ffmpeg.exe'))
ap.add_argument('--bitrate', default='8M')
ap.add_argument('--latency', type=int, default=500, help='SRT latency from the phone, ms')
ap.add_argument('--out', default='captures')
ap.add_argument('--seconds', type=float, default=0, help='stop after this long')
a = ap.parse_args()

relay = subprocess.Popen([sys.executable, os.path.join(here, 'srt_tally_proxy.py'), '--bridge', a.bridge, 'relay',
                          '--listen', '127.0.0.1', '--listen-port', str(a.relay_port), '--out', a.out,
                          '--add-features', '0872', '080d', *(['--seconds', str(a.seconds)] if a.seconds else [])])
cmd = [a.ffmpeg, '-hide_banner', '-loglevel', 'warning', '-stats', '-stats_period', '5', '-nostdin',
       '-fflags', 'nobuffer', '-analyzeduration', '1000000',
       '-i', f'srt://{a.listen}:{a.port}?mode=listener&latency={a.latency * 1000}',
       '-map', '0:v:0', '-map', '0:a:0', '-c:v', 'libx264', '-preset', 'veryfast', '-tune', 'zerolatency',
       '-profile:v', 'main', '-pix_fmt', 'yuv420p', '-g', '60', '-bf', '0', '-refs', '1',
       '-x264-params', 'sliced-threads=0:slices=1:weightp=0:scenecut=0',
       '-b:v', a.bitrate, '-maxrate', a.bitrate, '-bufsize', a.bitrate, '-c:a', 'copy',
       '-f', 'mpegts', f'srt://127.0.0.1:{a.relay_port}?mode=caller&latency=120000&pkt_size=1316']
end, enc = time.time() + a.seconds if a.seconds else float('inf'), None
try:
    while time.time() < end and relay.poll() is None:
        if enc is None or enc.poll() is not None:
            time.sleep(1)
            print(f'Waiting for the phone on srt://{a.listen}:{a.port}', flush=True)
            enc = subprocess.Popen(cmd)
        time.sleep(.5)
except KeyboardInterrupt:
    pass
finally:
    if enc and enc.poll() is None:
        enc.terminate()
    if relay.poll() is None:
        try:
            relay.wait(5)
        except subprocess.TimeoutExpired:
            relay.terminate()
