"""Oblivion LAN prototype relay server. Standard library, Python 3.8+.

TCP carries everything; positions can also come and go by UDP on the same port (v0.20):
a game sends {"type":"uhello","tok":N} by UDP with the token from its welcome, the server
answers {"type":"uok"} by UDP, the game confirms with {"type":"udpready"} over TCP, and from
then on the other players' positions reach it by UDP.

v0.53 (same protocol as 0.52, works with OblivionLAN.dll 0.52):
- Rate limits are token buckets: short bursts (several hits, items, NPC claims in one frame)
  are no longer dropped, only sustained floods.
- Equipment, character sheet, appearance, difficulty, mod list and world time are never lost
  to the rate limit any more: the latest one is held and sent as soon as allowed (before, a
  quick second equipment change was dropped and the avatar kept the old outfit).
- The addresses to give to the other players are printed at start (LAN and VPN).
- Console commands while the server runs: list, kick <id>, ip, help, quit.
- Everything is also written to server.log next to this file (for bug reports).
- The server compares the players' mod lists and writes the result to the log.
"""
import argparse
import asyncio
import json
import logging
import math
import os
import secrets
import socket
import sys
import threading
import time

MAX_LINE = 8192  # NPC snapshots: up to 96 entries of ~60 bytes
MAX_PLAYERS = 4
MAX_NPCS = 96
# v0.33: a player whose game stops reading (frozen window, hang) is dropped once this much is
# waiting for it, instead of holding every other player's messages back.
MAX_BACKLOG = 512 * 1024
SERVER_VERSION = '0.53'

# Messages relayed as they are (after validation), with their rate limit (messages/s per player).
RATE = {'state': 30, 'equip': 2, 'npcs': 20, 'hit': 30, 'npcdmg': 30, 'cast': 20, 'look': 1,
        'world': 2, 'obj': 20, 'cont': 5, 'take': 20, 'drop': 10, 'sheet': 1, 'made': 5, 'npcclaim': 20,
        'say': 5,  # v0.36: an NPC line said to a player (v0.45: its text and voice file, hex)
        'diff': 2,  # v0.37: the host's difficulty slider
        'sig': 5,   # v0.48: small signals between players (revive, wait agreement)
        'mods': 2}  # v0.52: the player's mod list (a checksum of each file name, in load order)

# v0.53: messages that describe a current state (only the latest one matters). Over the rate
# limit they are held and the latest is sent when allowed, instead of being dropped.
COALESCE = {'equip', 'sheet', 'look', 'diff', 'mods', 'world'}


def is_num(v, limit=1e8):
    return type(v) in (int, float) and math.isfinite(v) and abs(v) < limit


def is_int(v, lo, hi):
    return type(v) is int and lo <= v <= hi


def enable_keepalive(sock):
    """v0.47: a player whose PC or network dies without closing the connection (cable, sleep, VPN
    drop) was never announced as gone. TCP keepalive probes after 20 s of silence, every 5 s; the
    read then fails and the handler announces the leave. A paused game still answers the probes."""
    raw = getattr(sock, '_sock', sock)
    if raw is None:
        return False
    try:
        raw.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        if hasattr(socket, 'SIO_KEEPALIVE_VALS'):  # Windows
            raw.ioctl(socket.SIO_KEEPALIVE_VALS, (1, 20000, 5000))
        else:
            for name, value in (('TCP_KEEPIDLE', 20), ('TCP_KEEPINTVL', 5), ('TCP_KEEPCNT', 4)):
                if hasattr(socket, name):
                    raw.setsockopt(socket.IPPROTO_TCP, getattr(socket, name), value)
        return True
    except (OSError, AttributeError, ValueError):
        return False


def local_addresses():
    """v0.53: IPv4 addresses of this PC that the other players may use, with a hint of the kind."""
    found = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            found.add(info[4][0])
    except OSError:
        pass
    try:  # the address of the default route; connect() on UDP sends nothing
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(('10.255.255.255', 1))
            found.add(s.getsockname()[0])
    except OSError:
        pass
    result = []
    for ip in sorted(found):
        if ip.startswith('127.') or ip.startswith('169.254.'):
            continue
        if ip.startswith('26.'):
            hint = 'Radmin VPN'
        elif ip.startswith('25.'):
            hint = 'Hamachi'
        elif ip.startswith('100.'):
            hint = 'Tailscale / VPN'
        elif ip.startswith(('192.168.', '10.')) or any(ip.startswith('172.%d.' % n) for n in range(16, 32)):
            hint = 'local network (LAN) or ZeroTier'
        else:
            hint = 'other'
        result.append((ip, hint))
    return result


class UdpRelay(asyncio.DatagramProtocol):
    def __init__(self, server):
        self.server = server
        self.transport = None

    def connection_made(self, transport):
        self.transport = transport

    def error_received(self, exc):
        # Windows reports an ICMP "port unreachable" from an earlier sendto here; nothing to do.
        logging.debug('UDP error: %s', exc)

    def datagram_received(self, data, addr):
        if len(data) > MAX_LINE:
            return
        try:
            msg = json.loads(data)
        except (ValueError, UnicodeDecodeError):
            return
        if not isinstance(msg, dict):
            return
        tok = msg.get('tok')
        pid = self.server.tokens.get(tok) if type(tok) is int else None
        if pid is None or pid not in self.server.players:
            return
        player = self.server.players[pid]
        player['udp_addr'] = addr
        if msg.get('type') == 'uhello':
            self.transport.sendto(b'{"type":"uok"}\n', addr)
        elif msg.get('type') == 'state':
            # v0.53: handled at once (before: a task per datagram, which could be collected early)
            self.server.handle_state(pid, msg)


class Server:
    def __init__(self, limit):
        self.players = {}
        self.tokens = {}
        self.limit = limit
        self.lock = asyncio.Lock()
        self.serial = 0
        self.udp = None  # UdpRelay, when the UDP endpoint is open
        self.port = 0
        self.started = time.monotonic()
        self.stop_event = asyncio.Event()

    async def send(self, writer, payload):
        writer.write((json.dumps(payload, separators=(',', ':')) + '\n').encode())
        await writer.drain()

    @staticmethod
    def encode(payload):
        return (json.dumps(payload, separators=(',', ':')) + '\n').encode()

    def push(self, pid, p, data):
        """Queue a line for one player without waiting for it to be read (v0.33). A player whose
        backlog passes MAX_BACKLOG is disconnected; its handler then announces the leave."""
        writer = p['writer']
        try:
            writer.write(data)
            if writer.transport.get_write_buffer_size() > MAX_BACKLOG:
                logging.warning('id %d: not reading (%d bytes waiting), dropped', pid,
                                writer.transport.get_write_buffer_size())
                writer.close()
        except (ConnectionError, OSError, RuntimeError, AttributeError):
            pass

    def broadcast(self, payload, exclude=None):
        data = self.encode(payload)
        for pid, p in list(self.players.items()):
            if pid != exclude:
                self.push(pid, p, data)

    def broadcast_state(self, payload, exclude):
        """Positions: by UDP to players who confirmed it works, by TCP to the others."""
        data = self.encode(payload)
        now = time.monotonic()
        for pid, p in list(self.players.items()):
            if pid == exclude:
                continue
            if self.udp and self.udp.transport and p.get('udp_ready') and p.get('udp_addr'):
                try:
                    self.udp.transport.sendto(data, p['udp_addr'])
                except (OSError, RuntimeError):
                    pass
                # One copy per second by TCP too: if UDP stops working mid-game, the game still
                # gets positions (it ignores the duplicates by their counter).
                if now - p.get('tcp_copy', 0.0) < 1.0:
                    continue
                p['tcp_copy'] = now
            self.push(pid, p, data)

    def take_token(self, pid, kind):
        """v0.53: token bucket per player and message type. Returns 0 when the message may go now,
        else the number of seconds until it may. The bucket holds one second's worth (at least 2)."""
        p = self.players.get(pid)
        if p is None:
            return None
        rate = float(RATE[kind])
        cap = max(2.0, rate)
        now = time.monotonic()
        tokens, last = p['rate'].get(kind, (cap, now))
        tokens = min(cap, tokens + (now - last) * rate)
        if tokens >= 1.0:
            p['rate'][kind] = (tokens - 1.0, now)
            return 0.0
        p['rate'][kind] = (tokens, now)
        return (1.0 - tokens) / rate

    def handle_state(self, pid, msg):
        if self.take_token(pid, 'state') != 0.0:
            return
        state = msg.get('state')
        if not self.valid_state(state):
            return
        out = {'type': 'state', 'id': pid, 'state': state}
        seq = msg.get('seq')
        if is_int(seq, 0, 2**32 - 1):
            out['seq'] = seq
        if pid in self.players:  # one event loop and no await here: no lock needed
            self.players[pid]['state'] = state
            self.players[pid]['state_time'] = time.monotonic()
        self.broadcast_state(out, exclude=pid)

    async def handle(self, reader, writer):
        pid = None
        peer = writer.get_extra_info('peername')
        enable_keepalive(writer.get_extra_info('socket'))
        try:
            data = await asyncio.wait_for(reader.readline(), timeout=10)
            if not data or len(data) > MAX_LINE:
                return
            hello = json.loads(data)
            if not isinstance(hello, dict):
                return
            name = hello.get('name', '')
            if hello.get('type') != 'hello' or not isinstance(name, str) or not (1 <= len(name) <= 24):
                await self.send(writer, {'type':'error','reason':'invalid hello'})
                return
            ver = hello.get('ver', '')
            if not self.valid_version(ver):
                ver = ''
            async with self.lock:
                if len(self.players) >= self.limit:
                    await self.send(writer, {'type':'error','reason':'server full'})
                    logging.warning('%s from %s refused: server full (%d players)', name, peer, self.limit)
                    return
                self.serial += 1
                pid = self.serial
                snapshot = [dict(id=p_id, name=p['name'], ver=p['ver'], state=p['state'])
                            for p_id, p in self.players.items()]
                token = secrets.randbits(31) or 1
                self.tokens[token] = pid
                self.players[pid] = {'name': name, 'ver': ver, 'writer': writer, 'state': None, 'rate': {},
                                     'token': token, 'peer': peer, 'joined': time.monotonic(),
                                     'pending': {}}
            await self.send(writer, {'type':'welcome','id':pid,'players':snapshot,'protocol':2,
                                     'token':token,'server':SERVER_VERSION})
            logging.info('%s joined from %s (id %d, plugin %s)', name, peer, pid, ver or 'older than 0.20')
            versions = {p['ver'] for p in self.players.values() if p['ver']}
            if len(versions) > 1:
                logging.warning('players use different plugin versions: %s (put the same OblivionLAN.dll '
                                'on every PC)', ', '.join(sorted(versions)))
            self.broadcast({'type':'join','id':pid,'name':name,'ver':ver}, exclude=pid)
            while True:
                data = await reader.readline()
                if not data:
                    break
                if len(data) > MAX_LINE:
                    logging.warning('id %d: line of %d bytes refused, disconnected', pid, len(data))
                    break
                try:
                    msg = json.loads(data)
                except (ValueError, UnicodeDecodeError):
                    continue
                if not isinstance(msg, dict):
                    continue
                try:
                    await self.dispatch(pid, msg, writer)
                except (ConnectionError, OSError):
                    raise
                except Exception:  # v0.24: one bad message must never drop the player
                    logging.exception('id %s: message %r not handled', pid, msg.get('type'))
        except (ConnectionError, OSError, asyncio.TimeoutError, ValueError, asyncio.LimitOverrunError):
            pass
        finally:
            if pid is not None:
                async with self.lock:
                    p = self.players.pop(pid, None)
                    if p:
                        self.tokens.pop(p.get('token'), None)
                self.broadcast({'type':'leave','id':pid})
                if p:
                    played = int(time.monotonic() - p['joined'])
                    logging.info('%s (id %d) left after %d min %02d s', p['name'], pid, played // 60, played % 60)
                else:
                    logging.info('id %d left', pid)
            writer.close()
            try:
                await writer.wait_closed()
            except (ConnectionError, OSError):
                pass

    async def dispatch(self, pid, msg, writer):
        kind = msg.get('type')
        if kind == 'ping':
            await self.send(writer, {'type':'pong','time':time.time()})
        elif kind == 'udpready':
            if pid in self.players:
                self.players[pid]['udp_ready'] = True
                logging.info('id %d: positions by UDP', pid)
        elif kind == 'state':
            self.handle_state(pid, msg)
        elif kind == 'quest':
            quest, stage = msg.get('quest'), msg.get('stage')
            if self.valid_quest(quest, stage):
                self.broadcast({'type':'quest','id':pid,'quest':quest,'stage':stage}, exclude=pid)
                logging.debug('id %d quest %s stage %d', pid, quest, stage)
        elif kind == 'npcdead':
            ref = msg.get('ref')
            if self.valid_hex_id(ref):
                self.broadcast({'type':'npcdead','id':pid,'ref':ref}, exclude=pid)
                logging.info('id %d: NPC %s died', pid, ref)
        elif kind in RATE:
            out = self.relay_payload(kind, msg)
            if out is None:
                return
            wait = self.take_token(pid, kind)
            if wait is None:
                return
            if wait > 0:
                if kind in COALESCE:
                    self.hold(pid, kind, out, wait)
                return
            p = self.players.get(pid)
            if p is not None:
                p['pending'].pop(kind, None)  # a newer one went out: an older held one is obsolete
            self.relay(pid, kind, out)

    def hold(self, pid, kind, out, wait):
        """v0.53: keep the latest state message over the rate limit and send it when allowed."""
        p = self.players.get(pid)
        if p is None:
            return
        first = kind not in p['pending']
        p['pending'][kind] = out
        if first:
            asyncio.get_running_loop().call_later(wait + 0.005, self.flush_held, pid, kind)

    def flush_held(self, pid, kind):
        p = self.players.get(pid)
        if p is None:
            return
        out = p['pending'].get(kind)
        if out is None:
            return
        wait = self.take_token(pid, kind)
        if wait is None:
            return
        if wait > 0:
            asyncio.get_running_loop().call_later(wait + 0.005, self.flush_held, pid, kind)
            return
        del p['pending'][kind]
        self.relay(pid, kind, out)

    def relay(self, pid, kind, out):
        p = self.players.get(pid)
        if p is None:
            return
        if kind == 'equip':
            p['equip'] = out['items']
        elif kind == 'look':
            logging.info('id %d: appearance shared (race %s)', pid, out['race'])
        elif kind == 'sheet':
            p['level'] = out['lvl']
        elif kind == 'mods':
            p['mods'] = out['list']
            self.compare_mods(pid)
        self.broadcast(dict(type=kind, id=pid, **out), exclude=pid)

    def compare_mods(self, pid):
        """v0.53: the server log says whose mod list differs (the games warn on screen too)."""
        p = self.players[pid]
        mine = p['mods']
        for other_id, other in self.players.items():
            theirs = other.get('mods')
            if other_id == pid or theirs is None:
                continue
            if theirs == mine:
                logging.info('mods: %s and %s load the same %d mods', p['name'], other['name'], len(mine))
            elif sorted(theirs) == sorted(mine):
                logging.warning('mods: %s and %s load the same mods in another order', p['name'], other['name'])
            else:
                only_a = len(set(mine) - set(theirs))
                only_b = len(set(theirs) - set(mine))
                logging.warning('mods: %s (%d mods) and %s (%d mods) differ: %d only for %s, %d only for %s',
                                p['name'], len(mine), other['name'], len(theirs), only_a, p['name'], only_b,
                                other['name'])

    # ---- console (v0.53) ----

    def command(self, line):
        words = line.strip().split()
        if not words:
            return
        cmd, args = words[0].lower(), words[1:]
        if cmd in ('help', 'aide', '?'):
            print('Commands / commandes:\n'
                  '  list | liste        players connected / joueurs connectes\n'
                  '  kick | expulser N   disconnect player id N / deconnecte le joueur N\n'
                  '  ip                  addresses to give to the others / adresses a donner\n'
                  '  quit | stop         stop the server / arrete le serveur', flush=True)
        elif cmd in ('list', 'liste', 'players', 'joueurs', 'status'):
            self.print_players()
        elif cmd in ('kick', 'expulser'):
            if not args or not args[0].isdigit() or int(args[0]) not in self.players:
                print('Usage: kick <id>  (see "list")', flush=True)
                return
            pid = int(args[0])
            logging.info('%s (id %d) kicked from the console', self.players[pid]['name'], pid)
            try:
                self.players[pid]['writer'].close()
            except (OSError, RuntimeError):
                pass
        elif cmd == 'ip':
            self.print_addresses()
        elif cmd in ('quit', 'exit', 'stop', 'quitter'):
            logging.info('server stopped from the console')
            self.stop_event.set()
        else:
            print('Unknown command "%s". Type help / aide.' % cmd, flush=True)

    def print_players(self):
        up = int(time.monotonic() - self.started)
        print('%d/%d player(s), server up %d h %02d min' % (len(self.players), self.limit, up // 3600,
                                                            up // 60 % 60), flush=True)
        now = time.monotonic()
        for pid, p in sorted(self.players.items()):
            s = p.get('state') or {}
            stats = s.get('stats') or [0] * 6
            cell = s.get('cell') or '?'
            since = now - p.get('state_time', p['joined'])
            hp = ('%d/%d HP' % (stats[0], stats[1])) if stats[1] else 'HP ?'
            idle = ' (no position for %d s)' % since if since > 5 else ''
            print('  id %-3d %-24s v%-6s lvl %-3s %-9s %-4s cell %s%s' % (
                pid, p['name'], p['ver'] or '?', p.get('level', '?'), hp,
                'UDP' if p.get('udp_ready') else 'TCP', cell, idle), flush=True)

    def print_addresses(self):
        addrs = local_addresses()
        if not addrs:
            print('No network address found: is this PC connected?', flush=True)
            return
        print('Other players put one of these in OblivionLAN.ini, [Network] Server= :', flush=True)
        for ip, hint in addrs:
            print('  %-15s  (%s)' % (ip, hint), flush=True)
        print('This PC (the host) keeps Server=127.0.0.1. Port %d, TCP and UDP.' % self.port, flush=True)

    # ---- validation ----

    def relay_payload(self, kind, msg):
        """Validated fields to relay for a message type, or None if the message is refused."""
        g = msg.get
        if kind in ('npcs', 'npcclaim'):
            cell, lst = g('cell'), g('list')
            return {'cell': cell, 'list': lst} if self.valid_npcs(cell, lst) else None
        if kind in ('hit', 'npcdmg'):
            if not self.valid_damage(g('dmg')):
                return None
            if kind == 'hit':
                return {'to': g('to'), 'dmg': g('dmg')} if is_int(g('to'), 1, 2**31) else None
            return {'ref': g('ref'), 'dmg': g('dmg')} if self.valid_hex_id(g('ref')) else None
        if kind == 'cast':
            c, s, t = g('caster'), g('spell'), g('target')
            return {'caster': c, 'spell': s, 'target': t} if self.valid_cast(c, s, t) else None
        if kind == 'look':
            look = {k: g(k) for k in self.LOOK_KEYS}
            return look if self.valid_look(look) else None
        if kind == 'equip':
            return {'items': g('items')} if self.valid_equip(g('items')) else None
        if kind == 'world':
            w = {k: g(k) for k in ('h', 'dp', 'd', 'm', 'y', 'ts', 'w', 'cell', 'auth')}
            return w if self.valid_world(w) else None
        if kind == 'obj':
            # v0.20: fire=1 means an activator (trap, lever) was triggered there.
            o = {'ref': g('ref'), 'open': g('open'), 'lock': g('lock'), 'fire': g('fire', 0)}
            ok = (self.valid_hex_id(o['ref']) and is_int(o['open'], -1, 1) and is_int(o['lock'], -1, 1)
                  and is_int(o['fire'], 0, 1))
            return o if ok else None
        if kind == 'cont':
            c = {'ref': g('ref'), 'items': g('items')}
            return c if self.valid_container(c['ref'], c['items']) else None
        if kind == 'take':
            t = {'ref': g('ref'), 'owner': g('owner')}
            return t if self.valid_hex_id(t['ref']) and is_int(t['owner'], 0, 2**31) else None
        if kind == 'drop':
            d = {k: g(k) for k in ('item', 'ref', 'n', 'x', 'y', 'z')}
            ok = (self.valid_hex_id(d['item']) and self.valid_hex_id(d['ref']) and is_int(d['n'], 1, 100000)
                  and all(is_num(d[k]) for k in ('x', 'y', 'z')))
            return d if ok else None
        if kind == 'sheet':
            s = {k: g(k) for k in ('lvl', 'av', 'gold', 'bounty', 'scale')}
            return s if self.valid_sheet(s) else None
        if kind == 'made':
            m = {k: g(k) for k in self.MADE_KEYS if k in msg}
            return m if self.valid_made(m) else None
        if kind == 'sig':
            # v0.48: 'revive' (to = the player helped), 'waitask' (to everybody), 'waitok' (to = who asked)
            k, to = g('k'), g('to', 0)
            return {'k': k, 'to': to} if k in ('revive', 'waitask', 'waitok') and is_int(to, 0, 2**31) else None
        if kind == 'mods':
            # v0.52: the CRC-32 of each loaded mod file name (lower case), in load order. The others
            # compare it with theirs and warn when the lists differ.
            lst = g('list')
            ok = type(lst) is list and 1 <= len(lst) <= 255 and all(is_int(v, 0, 2**32 - 1) for v in lst)
            return {'list': lst} if ok else None
        if kind == 'diff':
            v = g('v')
            return {'v': v} if is_num(v, 2) and -1 <= v <= 1 else None
        if kind == 'say':
            # v0.45: the NPC ref said this line to this player. Name, text and voice file path travel as
            # hex of their bytes; the others draw the text as a subtitle and play the voice file.
            s = {'ref': g('ref'), 'name': g('name', ''), 'text': g('text', ''), 'voice': g('voice', ''),
                 'emo': g('emo', 0), 'emov': g('emov', 0), 'conv': g('conv', 0)}
            ok = (self.valid_hex_id(s['ref']) and self.valid_hex_bytes(s['name'], 48) and self.valid_hex_bytes(s['text'], 404)
                  and self.valid_hex_bytes(s['voice'], 200) and (s['text'] or s['voice'])
                  and is_int(s['emo'], 0, 6) and is_int(s['emov'], 0, 100) and is_int(s['conv'], 0, 1))
            return s if ok else None
        return None

    @staticmethod
    def valid_version(ver):
        return isinstance(ver, str) and 0 < len(ver) <= 15 and all(c.isalnum() or c in '.-' for c in ver)

    @staticmethod
    def valid_hex_bytes(value, max_bytes):
        # v0.45: free text as uppercase hex of its bytes ('' allowed)
        return (isinstance(value, str) and len(value) % 2 == 0 and len(value) <= 2 * max_bytes
                and all(c in '0123456789ABCDEF' for c in value))

    @staticmethod
    def valid_hex_id(value):
        """Form or reference ID written as 8 uppercase hex digits."""
        return isinstance(value, str) and len(value) == 8 and all(c in '0123456789ABCDEF' for c in value)

    @staticmethod
    def valid_npcs(cell, npc_list):
        """Host snapshot: [[ref, x, y, z, yaw (, hp (, state (, base)))], ...], at most 96 NPCs."""
        if not isinstance(cell, str) or len(cell) > 15 or not isinstance(npc_list, list) or len(npc_list) > MAX_NPCS:
            return False
        for entry in npc_list:
            # v0.16: optional 6th = current health, 7th = state (action index | weapon out << 8).
            # v0.20: optional 8th = base form the host's actor uses.
            if not isinstance(entry, list) or not 5 <= len(entry) <= 8 or not Server.valid_hex_id(entry[0]):
                return False
            if not all(is_num(v) for v in entry[1:6]):
                return False
            if len(entry) >= 7 and not is_int(entry[6], 0, 0xFFFF):
                return False
            if len(entry) == 8 and not Server.valid_hex_id(entry[7]):
                return False
        return True

    @staticmethod
    def valid_cast(caster, spell, target):
        """Spell replay: caster 'P' (the player) or an NPC; target 'P', 'A' (before v0.20), '@N' (player N),
        '-' (none: cast forward) or a ref."""
        player = isinstance(target, str) and len(target) <= 4 and target[:1] == '@' and target[1:].isdigit()
        return (Server.valid_hex_id(spell) and (caster == 'P' or Server.valid_hex_id(caster))
                and (target in ('P', 'A', '-') or player or Server.valid_hex_id(target)))

    LOOK_KEYS = ('race', 'hair', 'eyes', 'hlen', 'hcol', 'skel', 'fggs', 'fgga', 'fgts')

    @staticmethod
    def valid_look(look):
        """Player appearance: forms, hair length/colour (raw 32-bit), skeleton path, FaceGen lists."""
        if not all(Server.valid_hex_id(look[k]) for k in ('race', 'hair', 'eyes')):
            return False
        if not all(type(look[k]) is int and 0 <= look[k] < 2**32 for k in ('hlen', 'hcol')):
            return False
        skel = look['skel']
        if not isinstance(skel, str) or len(skel) > 127 or not all(c.isalnum() or c in '/_. -' for c in skel):
            return False
        for key, count in (('fggs', 50), ('fgga', 30), ('fgts', 50)):
            values = look[key]
            if not isinstance(values, list) or len(values) != count or not all(is_num(v, 1e4) for v in values):
                return False
        return True

    @staticmethod
    def valid_world(w):
        """Game time (hour, days passed, day, month, year, time scale), weather ('' or ID), cell, authority."""
        if not (is_num(w['h']) and 0 <= w['h'] < 24.5 and is_num(w['dp'], 1e7) and w['dp'] >= 0):
            return False
        if not all(is_num(w[k], 1e6) for k in ('d', 'm', 'y')) or not (is_num(w['ts'], 1e4) and w['ts'] >= 0):
            return False
        if not (w['w'] == '' or Server.valid_hex_id(w['w'])) or not is_int(w['auth'], 0, 1):
            return False
        return isinstance(w['cell'], str) and len(w['cell']) <= 15 and w['cell'].isalnum()

    @staticmethod
    def valid_container(ref, items):
        """Contents of a container: [[item ID, count], ...], at most 200 kinds of items."""
        if not Server.valid_hex_id(ref) or not isinstance(items, list) or len(items) > 200:
            return False
        return all(isinstance(i, list) and len(i) == 2 and Server.valid_hex_id(i[0]) and is_int(i[1], 0, 1000000)
                   for i in items)

    @staticmethod
    def valid_sheet(s):
        """Character sheet: level, 8 attributes + 21 skills, gold, bounty, scale."""
        if not is_int(s['lvl'], 0, 1000) or not is_int(s['gold'], -10**9, 10**9) or not is_int(s['bounty'], -10**9, 10**9):
            return False
        av = s['av']
        if not isinstance(av, list) or len(av) != 29 or not all(is_num(v, 1e5) for v in av):
            return False
        return is_num(s['scale']) and 0.1 <= s['scale'] <= 10

    # v0.24: the form id is 'fid' ('id' is the sender, added by the relay; two 'id' keys crashed the handler).
    MADE_KEYS = ('fid', 'kind', 'name', 'base', 'ench', 'etype', 'charge', 'cost', 'stype', 'level', 'sflags',
                 'value', 'weight', 'model', 'icon', 'fx', 'orig', 'oid')

    @staticmethod
    def valid_made(m):
        """Recipe of a potion, spell or enchanted item made by a player (v0.20)."""
        need = ('fid', 'kind', 'name', 'base', 'ench', 'etype', 'charge', 'cost', 'stype', 'level', 'sflags', 'value',
                'weight', 'model', 'icon', 'fx')
        if any(k not in m for k in need):
            return False
        if not Server.valid_hex_id(m['fid']) or m['kind'] not in ('potion', 'spell', 'ench'):
            return False
        name = m['name']
        if not isinstance(name, str) or len(name) > 128 or len(name) % 2 or not all(c in '0123456789ABCDEF' for c in name):
            return False
        if not Server.valid_hex_id(m['base']) or not Server.valid_hex_id(m['ench']):
            return False
        if not all(is_int(m[k], 0, 2**32 - 1) for k in ('etype', 'charge', 'cost', 'stype', 'level', 'sflags', 'value')):
            return False
        if not is_num(m['weight'], 1e5) or m['weight'] < 0:
            return False
        for k in ('model', 'icon'):
            v = m[k]
            if not isinstance(v, str) or len(v) > 127 or not all(c.isalnum() or c in '/_. -' for c in v):
                return False
        fx = m['fx']
        if not isinstance(fx, list) or len(fx) > 8 or not all(
                isinstance(e, list) and len(e) == 6 and all(is_int(v, 0, 2**32 - 1) for v in e) for e in fx):
            return False
        if ('orig' in m) != ('oid' in m):
            return False
        if 'orig' in m and (not is_int(m['orig'], 1, 2**31) or not Server.valid_hex_id(m['oid'])):
            return False
        return True

    @staticmethod
    def valid_damage(dmg):
        """Damage amount sent by a game: finite, positive, below 100000."""
        return type(dmg) in (int, float) and math.isfinite(dmg) and 0 < dmg < 1e5

    @staticmethod
    def valid_quest(quest, stage):
        """Quest form ID as 8 uppercase hex digits, stage 0-255."""
        return (isinstance(quest, str) and len(quest) == 8 and all(c in '0123456789ABCDEF' for c in quest)
                and type(stage) is int and 0 <= stage <= 255)

    @staticmethod
    def valid_equip(items):
        """List of up to 32 form IDs written as 8 uppercase hex digits."""
        if not isinstance(items, list) or len(items) > 32:
            return False
        return all(isinstance(i, str) and len(i) == 8 and all(c in '0123456789ABCDEF' for c in i) for i in items)

    @staticmethod
    def valid_state(s):
        required = {'cell','x','y','z','yaw','anim'}
        # v0.15: optional combat/magic/stealth fields (act = animation group name).
        # v0.20: pitch (bow aim, degrees) and arw (arrows shot counter).
        optional = {'act','aseq','flags','stats','horse','pitch','arw','hr','fur','fm','ss','mnu'}  # v0.23 furniture, v0.25 menu
        if not isinstance(s, dict) or not required <= set(s) <= required | optional:
            return False
        if not isinstance(s['cell'], str) or len(s['cell']) > 100:
            return False
        if not isinstance(s['anim'], str) or len(s['anim']) > 32:
            return False
        act = s.get('act', '')
        if not isinstance(act, str) or len(act) > 23 or (act and not act.isalpha()):
            return False
        # v0.16: stats = [health, max health, magicka, max magicka, fatigue, max fatigue]
        stats = s.get('stats', [0] * 6)
        if not isinstance(stats, list) or len(stats) != 6 or not all(is_num(v, 1e6) for v in stats):
            return False
        # v0.17: base form of the ridden horse, '' on foot
        horse = s.get('horse', '')
        if horse != '' and not Server.valid_hex_id(horse):
            return False
        if not Server.valid_hex_id(s.get('hr', '00000000')):  # v0.20: the ridden horse's reference
            return False
        if not Server.valid_hex_id(s.get('fur', '00000000')):  # v0.23: chair/bed the player sits on
            return False
        for k, hi in (('aseq', 2**31 - 1), ('flags', 255), ('arw', 2**31 - 1), ('fm', 127), ('ss', 15), ('mnu', 2000)):
            if not is_int(s.get(k, 0), 0, hi):
                return False
        if not is_num(s.get('pitch', 0), 1000):
            return False
        return all(is_num(s[k]) for k in ('x','y','z','yaw'))


def start_console(loop, relay):
    """v0.53: read commands typed in the server window without blocking the network."""
    if sys.stdin is None or not sys.stdin.isatty():
        return

    def reader():
        for line in sys.stdin:
            loop.call_soon_threadsafe(relay.command, line)

    threading.Thread(target=reader, daemon=True).start()


async def main():
    parser = argparse.ArgumentParser(description='Oblivion LAN state relay (prototype)')
    parser.add_argument('--host', default='0.0.0.0')
    parser.add_argument('--port', type=int, default=28777)
    parser.add_argument('--max-players', type=int, default=MAX_PLAYERS, choices=range(2, MAX_PLAYERS + 1))
    parser.add_argument('--no-udp', action='store_true', help='positions by TCP only')
    parser.add_argument('--log', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'server.log'),
                        help='log file ("" for none)')
    parser.add_argument('--verbose', action='store_true', help='also log every quest stage and UDP error')
    opts = parser.parse_args()
    handlers = [logging.StreamHandler(sys.stdout)]
    if opts.log:
        try:
            handlers.append(logging.FileHandler(opts.log, mode='w', encoding='utf-8'))
        except OSError as e:
            print(f'Log file {opts.log} not writable: {e}', flush=True)
    logging.basicConfig(level=logging.DEBUG if opts.verbose else logging.INFO,
                        format='%(asctime)s %(message)s', datefmt='%H:%M:%S', handlers=handlers)
    relay = Server(opts.max_players)
    relay.port = opts.port
    # Stream limit above MAX_LINE so oversized lines hit the explicit check, not a reader error.
    try:
        server = await asyncio.start_server(relay.handle, opts.host, opts.port, limit=4 * MAX_LINE)
    except OSError as e:
        print(f'\nCannot open port {opts.port}: {e}\n'
              'Is the server already running in another window? / Le serveur tourne-t-il deja ?', flush=True)
        return 1
    udp_note = 'TCP only'
    if not opts.no_udp:
        try:
            loop = asyncio.get_running_loop()
            _, relay.udp = await loop.create_datagram_endpoint(lambda: UdpRelay(relay),
                                                               local_addr=(opts.host, opts.port))
            udp_note = 'TCP + UDP'
        except OSError as e:
            udp_note = f'TCP only (UDP unavailable: {e})'
    print(f'Oblivion LAN relay v{SERVER_VERSION} listening on {opts.host}:{opts.port} ({udp_note}, max {opts.max_players})',
          flush=True)
    relay.print_addresses()
    print('Type "help" (or "aide") for the commands.\n', flush=True)
    start_console(asyncio.get_running_loop(), relay)
    async with server:
        await relay.stop_event.wait()
        for p in list(relay.players.values()):
            try:
                p['writer'].close()
            except (OSError, RuntimeError):
                pass
    return 0

if __name__ == '__main__':
    try:
        sys.exit(asyncio.run(main()) or 0)
    except KeyboardInterrupt:
        pass
