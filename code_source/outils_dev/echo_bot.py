"""Single-PC test peer for OblivionLAN v0.10.

Connects to the relay like a second player. Every position the game sends is sent
back as this bot's own position, shifted by an offset, so the bound avatar NPC should
walk next to you as if a friend were mirroring your moves.
"""
import argparse
import math
import json
import socket
import threading
import time


def mirror_state(state, dx, dy):
    """Return the bot's state for a received game state, or None if it is unusable."""
    if not isinstance(state, dict):
        return None
    try:
        x, y, z = float(state['x']), float(state['y']), float(state['z'])
        yaw = float(state.get('yaw', 0))
    except (KeyError, TypeError, ValueError):
        return None
    cell = state.get('cell', 'unknown')
    if not isinstance(cell, str):
        cell = 'unknown'
    anim = state.get('anim', 'idle')  # walk / run / back ... mirrored as-is
    if not isinstance(anim, str) or not anim.isalpha() or len(anim) > 15:
        anim = 'idle'
    out = {'cell': cell, 'x': round(x + dx, 2), 'y': round(y + dy, 2), 'z': round(z, 2),
           'yaw': round(yaw, 1), 'anim': anim}
    # v0.15: attacks, spells, sneaking and weapon drawn are mirrored too.
    act, aseq, flags = state.get('act', ''), state.get('aseq', 0), state.get('flags', 0)
    if isinstance(act, str) and act.isalpha() and len(act) <= 23 \
            and type(aseq) is int and 0 <= aseq < 2**31 and type(flags) is int and 0 <= flags <= 255:
        out.update(act=act, aseq=aseq, flags=flags)
    # v0.16: health, magicka and fatigue are mirrored too.
    stats = state.get('stats')
    if isinstance(stats, list) and len(stats) == 6 and all(
            type(v) in (int, float) and math.isfinite(v) and abs(v) < 1e6 for v in stats):
        out['stats'] = stats
    horse = state.get('horse', '')  # v0.17: the bot rides when you ride
    if isinstance(horse, str) and (horse == '' or (len(horse) == 8 and all(c in '0123456789ABCDEF' for c in horse))):
        out['horse'] = horse
        hr = state.get('hr')
        if isinstance(hr, str) and len(hr) == 8 and all(c in '0123456789ABCDEF' for c in hr):
            out['hr'] = hr
    # v0.20: bow aim and arrows shot: the bot shoots when you shoot.
    pitch, arw = state.get('pitch', 0), state.get('arw', 0)
    if (type(pitch) in (int, float) and math.isfinite(pitch) and abs(pitch) < 1000
            and type(arw) is int and 0 <= arw < 2**31):
        out.update(pitch=pitch, arw=arw)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--port', type=int, default=28777)
    ap.add_argument('--dx', type=float, default=150.0, help='X offset in game units (default 150)')
    ap.add_argument('--dy', type=float, default=0.0)
    ap.add_argument('--say-delay', type=float, default=4.0, help='seconds before an NPC line is echoed back (default 4)')
    args = ap.parse_args()

    sock = socket.create_connection((args.host, args.port), timeout=5)
    sock.settimeout(None)
    reader = sock.makefile('r', encoding='utf-8')
    sock.sendall(b'{"type":"hello","name":"EchoBot","ver":"0.45"}\n')
    print('Server:', reader.readline().strip())
    print(f'Mirroring every received position with offset ({args.dx}, {args.dy}). Ctrl+C to stop.')
    last_sent = 0.0
    sent = 0
    for line in reader:
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        if msg.get('type') == 'equip':
            # Wear exactly what the game player wears, so the avatar dresses like you.
            items = msg.get('items')
            if isinstance(items, list):
                sock.sendall((json.dumps({'type': 'equip', 'items': items}, separators=(',', ':')) + '\n').encode())
                print(f'equip echoed: {len(items)} items {" ".join(items)}')
            continue
        if msg.get('type') == 'say':
            # v0.45: an NPC said a line to you: the bot "hears" it and, a few seconds later, says it was
            # said to it too, so the line comes back to you as a subtitle (and voice if you left the dialogue).
            body = {k: v for k, v in msg.items() if k != 'id'}
            data = (json.dumps(body, separators=(',', ':')) + chr(10)).encode()
            threading.Timer(args.say_delay, lambda d=data: sock.sendall(d)).start()
            def unhex(v):
                try:
                    return bytes.fromhex(v or '').decode('cp1252', 'replace')
                except ValueError:
                    return '?'
            print(f"say echoed in {args.say_delay:.0f} s: {unhex(msg.get('name'))} ({msg.get('ref')}): "
                  f"\"{unhex(msg.get('text'))}\" voice {unhex(msg.get('voice')) or 'none'}")
            continue
        if msg.get('type') in ('look', 'sheet'):
            # v0.41: look like the game player (race, hair, face) and carry the same character sheet.
            body = {k: v for k, v in msg.items() if k != 'id'}
            sock.sendall((json.dumps(body, separators=(',', ':')) + '\n').encode())
            print(f"{msg['type']} echoed")
            continue
        if msg.get('type') != 'state':
            print('RX', line.strip())
            continue
        now = time.monotonic()
        if now - last_sent < 0.1:  # stay well below the relay's 30/s limit
            continue
        reply = mirror_state(msg.get('state'), args.dx, args.dy)
        if reply is None:
            continue
        sock.sendall((json.dumps({'type': 'state', 'state': reply}, separators=(',', ':')) + '\n').encode())
        last_sent = now
        sent += 1
        if sent % 50 == 1:
            print(f"echo #{sent}: cell={reply['cell']} x={reply['x']} y={reply['y']} z={reply['z']} anim={reply['anim']}")


if __name__ == '__main__':
    try:
        main()
    except KeyboardInterrupt:
        pass
    except OSError as e:
        print('Connection error:', e)
        input('Press Enter to close')
