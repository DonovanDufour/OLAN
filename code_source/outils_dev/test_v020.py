"""v0.20 protocol: formats written by OblivionLAN.cpp (SendWorld, SendObjState, SendContainer,
take/drop, SendSheetIfNeeded, SendPlayerState, SendNpcSnapshot, CastKey) and the UDP relay."""
import asyncio
import json
import os
import re
import socket
import unittest

from server.server import MAX_LINE, RATE, Server, UdpRelay

STATE = {'cell': 'W0000003C', 'x': 1.5, 'y': 2, 'z': 3, 'yaw': 45, 'anim': 'run',
         'act': 'AttackBow', 'aseq': 4, 'flags': 2}


class V020FormatTests(unittest.TestCase):
    def test_state_pitch_and_arrows(self):
        s = dict(STATE, pitch=-12.5, arw=3)
        self.assertTrue(Server.valid_state(s))
        self.assertFalse(Server.valid_state(dict(s, arw=-1)))
        self.assertFalse(Server.valid_state(dict(s, pitch=float('nan'))))
        from client.echo_bot import mirror_state
        out = mirror_state(s, 0, 0)
        self.assertEqual((out['pitch'], out['arw']), (-12.5, 3))
        self.assertTrue(Server.valid_state(out))

    def test_sitting(self):
        s = dict(STATE, fur='0001F11D', fm=2, ss=4)
        self.assertTrue(Server.valid_state(s))
        self.assertTrue(Server.valid_state(dict(STATE, mnu=1009)))
        self.assertFalse(Server.valid_state(dict(STATE, mnu=5000)))
        self.assertFalse(Server.valid_state(dict(s, fm=200)))
        self.assertFalse(Server.valid_state(dict(s, fur='xyz')))

    def test_horse_ref(self):
        s = dict(STATE, horse='0001F11D', hr='0002B4A3')
        self.assertTrue(Server.valid_state(s))
        self.assertFalse(Server.valid_state(dict(s, hr='2B4A3')))
        from client.echo_bot import mirror_state
        self.assertEqual(mirror_state(s, 0, 0)['hr'], '0002B4A3')

    def test_made_items(self):
        made = {'fid': 'FF000A12', 'kind': 'potion', 'name': '506F74696F6E', 'base': '00000000', 'ench': '00000000',
                'etype': 0, 'charge': 0, 'cost': 0, 'stype': 0, 'level': 0, 'sflags': 0, 'value': 35, 'weight': 0.5,
                'model': 'Clutter/Potions/PotionBlue.NIF', 'icon': 'Clutter/Potions/IconPotion01.dds',
                'fx': [[1380271174, 20, 0, 0, 0, 0]]}
        self.assertTrue(Server.valid_made(made))
        self.assertTrue(Server.valid_made(dict(made, orig=1, oid='FF000012')))
        self.assertFalse(Server.valid_made(dict(made, orig=1)))
        self.assertFalse(Server.valid_made(dict(made, kind='scroll')))
        self.assertFalse(Server.valid_made(dict(made, name='50"')))
        self.assertFalse(Server.valid_made(dict(made, fx=[[1, 2, 3]])))
        srv = Server(4)
        out = srv.relay_payload('made', dict(made, type='made'))
        self.assertEqual(out['kind'], 'potion')
        # The relay adds id=<player>: no relayed field may be called 'id' (v0.22 dropped the player here).
        self.assertNotIn('id', out)
        self.assertEqual(dict(type='made', id=3, **out)['fid'], 'FF000A12')

    def test_npc_claim_relayed_like_npcs(self):
        srv = Server(4)
        entry = [['0001C352', 1, 2, 3, 90, 57, 0x100, '000229A1']]
        out = srv.relay_payload('npcclaim', {'type': 'npcclaim', 'cell': 'W0000003C', 'list': entry})
        self.assertEqual(out, {'cell': 'W0000003C', 'list': entry})
        self.assertIsNone(srv.relay_payload('npcclaim', {'type': 'npcclaim', 'cell': 'W0000003C', 'list': [['1C352', 1, 2, 3, 4]]}))

    def test_npcs_with_base(self):
        self.assertTrue(Server.valid_npcs('W0000003C', [['FF000801', 1, 2, 3, 90, 57, 0x100, '000229A1']]))
        self.assertFalse(Server.valid_npcs('W0000003C', [['FF000801', 1, 2, 3, 90, 57, 0x100, '229a1']]))

    def test_max_96_npcs_fit_line_limit(self):
        big = [['FF001234', -123456, -123456, -12345, -180, 1000, 0x1FF, 'FF001234']] * 96
        line = json.dumps({'type': 'npcs', 'id': 1, 'cell': 'W0000003C', 'list': big}, separators=(',', ':'))
        self.assertLess(len(line) + 1, MAX_LINE)
        self.assertTrue(Server.valid_npcs('W0000003C', big))

    def test_cast_player_target(self):
        self.assertTrue(Server.valid_cast('P', '00012345', '@2'))
        self.assertFalse(Server.valid_cast('P', '00012345', '@x'))
        self.assertFalse(Server.valid_cast('P', '00012345', '@12345'))

    def test_world(self):
        w = {'h': 13.5, 'dp': 12, 'd': 5, 'm': 7, 'y': 433, 'ts': 30, 'w': '00038EEE', 'cell': 'W0000003C', 'auth': 1}
        self.assertTrue(Server.valid_world(w))
        self.assertTrue(Server.valid_world(dict(w, w='', auth=0)))
        self.assertFalse(Server.valid_world(dict(w, h=25)))
        self.assertFalse(Server.valid_world(dict(w, cell='W"; x')))
        self.assertFalse(Server.valid_world(dict(w, auth=True)))

    def test_objects(self):
        self.assertTrue(Server.valid_container('0001C352', [['0000000F', 120], ['00023B54', 1]]))
        self.assertFalse(Server.valid_container('0001C352', [['0000000F', -1]]))
        self.assertFalse(Server.valid_container('0001C352', [['0000000F', 1]] * 201))
        srv = Server(4)
        self.assertEqual(srv.relay_payload('obj', {'ref': '0001C352', 'open': 1, 'lock': 0}),
                         {'ref': '0001C352', 'open': 1, 'lock': 0, 'fire': 0})
        self.assertEqual(srv.relay_payload('obj', {'ref': '0001C352', 'open': -1, 'lock': -1, 'fire': 1})['fire'], 1)
        self.assertIsNone(srv.relay_payload('obj', {'ref': '0001C352', 'open': -1, 'lock': -1, 'fire': 2}))
        self.assertIsNone(srv.relay_payload('obj', {'ref': '0001C352', 'open': 3, 'lock': 0}))
        self.assertIsNotNone(srv.relay_payload('take', {'ref': 'FF000A01', 'owner': 2}))
        self.assertIsNone(srv.relay_payload('take', {'ref': 'FF000A01', 'owner': -1}))
        drop = {'item': '00023B54', 'ref': 'FF000A01', 'n': 5, 'x': 1.5, 'y': 2, 'z': 3}
        self.assertEqual(srv.relay_payload('drop', drop), drop)
        self.assertIsNone(srv.relay_payload('drop', dict(drop, n=0)))

    def test_container_fits_line_limit(self):
        items = [['FF00000F', 1000000]] * 200
        line = json.dumps({'type': 'cont', 'id': 1, 'ref': '0001C352', 'items': items}, separators=(',', ':'))
        self.assertLess(len(line) + 1, MAX_LINE)

    def test_sheet(self):
        s = {'lvl': 5, 'av': [40] * 29, 'gold': 120, 'bounty': 0, 'scale': 1.0}
        self.assertTrue(Server.valid_sheet(s))
        self.assertFalse(Server.valid_sheet(dict(s, av=[40] * 28)))
        self.assertFalse(Server.valid_sheet(dict(s, scale=0)))
        self.assertFalse(Server.valid_sheet(dict(s, lvl=1.5)))

    def test_plugin_message_types_are_relayed(self):
        path = os.path.join(os.path.dirname(__file__), '..', 'plugin', 'src', 'OblivionLAN.cpp')
        with open(path, encoding='utf-8') as f:
            src = f.read()
        sent = set(re.findall(r'\{\\"type\\":\\"(\w+)\\"', src))
        self.assertTrue({'world', 'obj', 'cont', 'take', 'drop', 'sheet'} <= sent)
        for kind in sent - {'hello', 'quest', 'npcdead', 'uhello', 'udpready', 'state'}:
            self.assertIn(kind, RATE, kind)


class UdpAndVersionTests(unittest.IsolatedAsyncioTestCase):
    async def test_version_token_and_udp_positions(self):
        srv = Server(4)
        listener = await asyncio.start_server(srv.handle, '127.0.0.1', 0)
        port = listener.sockets[0].getsockname()[1]
        loop = asyncio.get_running_loop()
        transport, srv.udp = await loop.create_datagram_endpoint(lambda: UdpRelay(srv), local_addr=('127.0.0.1', 0))
        uport = transport.get_extra_info('sockname')[1]
        ub = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        wa = wb = None
        try:
            ra, wa = await asyncio.open_connection('127.0.0.1', port)
            wa.write(b'{"type":"hello","name":"Host","ver":"0.45"}\n'); await wa.drain()
            await asyncio.wait_for(ra.readline(), 2)
            rb, wb = await asyncio.open_connection('127.0.0.1', port)
            wb.write(b'{"type":"hello","name":"Client","ver":"0.45"}\n'); await wb.drain()
            welcome = json.loads(await asyncio.wait_for(rb.readline(), 2))
            self.assertEqual(welcome['players'][0]['ver'], '0.45')
            self.assertIsInstance(welcome['token'], int)
            join = json.loads(await asyncio.wait_for(ra.readline(), 2))
            self.assertEqual(join['ver'], '0.45')
            # B asks for UDP, gets uok, confirms over TCP.
            ub.bind(('127.0.0.1', 0))
            ub.settimeout(2)
            ub.sendto(json.dumps({'type': 'uhello', 'tok': welcome['token']}).encode(), ('127.0.0.1', uport))
            data = await loop.run_in_executor(None, ub.recv, 1024)
            self.assertEqual(json.loads(data), {'type': 'uok'})
            wb.write(b'{"type":"udpready"}\n'); await wb.drain()
            await asyncio.sleep(0.05)
            # A's position (sent over TCP) reaches B by UDP, with its counter.
            state = dict(STATE, pitch=5.0, arw=1)
            wa.write((json.dumps({'type': 'state', 'seq': 7, 'state': state}) + '\n').encode()); await wa.drain()
            data = await loop.run_in_executor(None, ub.recv, 4096)
            msg = json.loads(data)
            self.assertEqual((msg['id'], msg['seq'], msg['state']), (1, 7, state))
            # B also gets one TCP copy of the position per second (safety net if UDP dies).
            msg = json.loads(await asyncio.wait_for(rb.readline(), 2))
            self.assertEqual((msg['type'], msg['seq']), ('state', 7))
            # World time is relayed by TCP.
            world = {'type': 'world', 'h': 9.25, 'dp': 3, 'd': 30, 'm': 7, 'y': 433, 'ts': 30, 'w': '',
                     'cell': 'I0001C2A4', 'auth': 1}
            wa.write((json.dumps(world) + '\n').encode()); await wa.drain()
            msg = json.loads(await asyncio.wait_for(rb.readline(), 2))
            self.assertEqual((msg['type'], msg['id'], msg['h']), ('world', 1, 9.25))
        finally:
            # Close the clients first: listener.wait_closed() waits for every connection.
            for w in (wa, wb):
                if w is None:
                    continue
                w.close()
                try:
                    await asyncio.wait_for(w.wait_closed(), 2)
                except (OSError, asyncio.TimeoutError):
                    pass
            ub.close()
            transport.close()
            listener.close(); await listener.wait_closed()


if __name__ == '__main__':
    unittest.main()


class BacklogTests(unittest.TestCase):
    """v0.33: a player whose game stops reading is dropped instead of stalling the relay."""

    class FakeTransport:
        def __init__(self, waiting):
            self.waiting = waiting

        def get_write_buffer_size(self):
            return self.waiting

    class FakeWriter:
        def __init__(self, waiting):
            self.transport = BacklogTests.FakeTransport(waiting)
            self.lines = []
            self.closed = False

        def write(self, data):
            self.lines.append(data)

        def close(self):
            self.closed = True

    def test_stalled_player_dropped_others_served(self):
        from server.server import MAX_BACKLOG
        srv = Server(4)
        fine, stalled = self.FakeWriter(0), self.FakeWriter(MAX_BACKLOG + 1)
        srv.players = {1: {'writer': fine, 'rate': {}}, 2: {'writer': stalled, 'rate': {}}}
        asyncio.run(srv.broadcast({'type': 'quest', 'id': 3, 'quest': '0001E7A0', 'stage': 10}))
        self.assertEqual(fine.lines, [b'{"type":"quest","id":3,"quest":"0001E7A0","stage":10}\n'])
        self.assertFalse(fine.closed)
        self.assertTrue(stalled.closed)  # its handler then removes it and announces the leave

    def test_broadcast_never_waits_on_a_writer(self):
        # No drain(): a writer without one must work (the relay never blocks on a reader).
        srv = Server(4)
        w = self.FakeWriter(0)
        srv.players = {1: {'writer': w, 'rate': {}}, 2: {'writer': self.FakeWriter(0), 'rate': {}}}
        asyncio.run(srv.broadcast_state({'type': 'state', 'id': 2, 'state': STATE}, exclude=2))
        self.assertEqual(len(w.lines), 1)
        self.assertIn(b'"id":2', w.lines[0])


class SpeechTests(unittest.TestCase):
    """v0.45: NPC lines (speaker ref, name, text and voice file as hex) are relayed with the player's id."""

    def test_say_relayed(self):
        srv = Server(4)
        text = 'Good day.'.encode('cp1252').hex().upper()
        voice = 'Data/Sound/Voice/Oblivion.esm/Imperial/M/x.mp3'.encode('cp1252').hex().upper()
        msg = {'type': 'say', 'ref': '0001C352', 'name': '4A6F', 'text': text, 'voice': voice, 'emo': 2, 'emov': 50, 'conv': 1}
        out = srv.relay_payload('say', msg)
        self.assertEqual(out, {k: v for k, v in msg.items() if k != 'type'})
        self.assertEqual(dict(type='say', id=2, **out)['id'], 2)
        # text alone (dialogue menu watch) and voice alone are both fine; defaults are filled in
        self.assertEqual(srv.relay_payload('say', {'type': 'say', 'ref': '00000000', 'text': text}),
                         {'ref': '00000000', 'name': '', 'text': text, 'voice': '', 'emo': 0, 'emov': 0, 'conv': 0})
        self.assertIsNotNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352', 'voice': voice}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '1C352', 'text': text}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352'}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352', 'text': 'Good day.'}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352', 'text': text + '4'}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352', 'text': 'AB' * 405}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352', 'text': text, 'emo': 9}))
        self.assertIsNone(srv.relay_payload('say', {'type': 'say', 'ref': '0001C352', 'text': text, 'conv': 'x'}))
        self.assertIn('say', RATE)


class DifficultyTests(unittest.TestCase):
    """v0.37: the host's difficulty slider (-1..1) is relayed."""

    def test_diff_relayed(self):
        srv = Server(4)
        self.assertEqual(srv.relay_payload('diff', {'type': 'diff', 'v': 0.25}), {'v': 0.25})
        self.assertEqual(srv.relay_payload('diff', {'type': 'diff', 'v': -1}), {'v': -1})
        self.assertIsNone(srv.relay_payload('diff', {'type': 'diff', 'v': 1.5}))
        self.assertIsNone(srv.relay_payload('diff', {'type': 'diff', 'v': 'hard'}))
        self.assertIn('diff', RATE)
