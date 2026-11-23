import asyncio
import unittest
from server.server import Server

class ValidationTests(unittest.TestCase):
    def test_state(self):
        self.assertTrue(Server.valid_state({'cell':'Tamriel','x':2,'y':3,'z':1,'yaw':90,'anim':'run'}))
        self.assertFalse(Server.valid_state({'cell':'Tamriel','x':float('nan'),'y':3,'z':1,'yaw':90,'anim':'run'}))
        self.assertFalse(Server.valid_state({'cell':'Tamriel','x':2,'y':3,'z':1,'yaw':90,'anim':'run','admin':True}))

class V010FormatTests(unittest.TestCase):
    # Exactly what the v0.10 DLL sends (see SendPlayerState in OblivionLAN.cpp).
    GAME_STATE = {'cell':'W0000003C','x':31394.12,'y':68349.93,'z':3583.21,'yaw':-87.5,'anim':'idle'}

    def test_plugin_state_accepted_by_relay(self):
        self.assertTrue(Server.valid_state(self.GAME_STATE))
        self.assertTrue(Server.valid_state(dict(self.GAME_STATE, cell='I0001C2A4')))

    def test_echo_bot_mirror(self):
        from client.echo_bot import mirror_state
        out = mirror_state(self.GAME_STATE, 150, 0)
        self.assertEqual(out['cell'], 'W0000003C')
        self.assertAlmostEqual(out['x'], 31544.12)
        self.assertAlmostEqual(out['y'], 68349.93)
        self.assertEqual(out['yaw'], -87.5)
        self.assertTrue(Server.valid_state(out))
        self.assertEqual(out['anim'], 'idle')
        # v0.13: the movement style is mirrored so the avatar animates like you.
        self.assertEqual(mirror_state(dict(self.GAME_STATE, anim='runleft'), 0, 0)['anim'], 'runleft')
        self.assertEqual(mirror_state(dict(self.GAME_STATE, anim='x"y'), 0, 0)['anim'], 'idle')
        self.assertIsNone(mirror_state({'cell':'x'}, 0, 0))
        self.assertIsNone(mirror_state(None, 0, 0))

class ActionTests(unittest.TestCase):
    # v0.15 format written by SendPlayerState in OblivionLAN.cpp.
    STATE = dict(V010FormatTests.GAME_STATE, act='AttackPower', aseq=12, flags=7)

    def test_valid_action_state(self):
        self.assertTrue(Server.valid_state(self.STATE))
        self.assertTrue(Server.valid_state(dict(self.STATE, act='', aseq=0, flags=0)))
        self.assertFalse(Server.valid_state(dict(self.STATE, act='Kill player')))
        self.assertFalse(Server.valid_state(dict(self.STATE, act='A' * 24)))
        self.assertFalse(Server.valid_state(dict(self.STATE, aseq=-1)))
        self.assertFalse(Server.valid_state(dict(self.STATE, flags=256)))
        self.assertFalse(Server.valid_state(dict(self.STATE, flags=True)))
        self.assertFalse(Server.valid_state(dict(self.STATE, aseq=1.5)))

    def test_echo_bot_mirrors_actions(self):
        from client.echo_bot import mirror_state
        out = mirror_state(self.STATE, 0, 0)
        self.assertEqual((out['act'], out['aseq'], out['flags']), ('AttackPower', 12, 7))
        self.assertTrue(Server.valid_state(out))
        self.assertNotIn('act', mirror_state(dict(self.STATE, act='x;y'), 0, 0))

    def test_plugin_action_names_are_valid(self):
        import re
        with open('plugin/src/OblivionLAN.cpp', encoding='utf-8-sig') as f:
            src = f.read()
        names = set(re.findall(r'\{\d+, "(\w+)"\}', src))
        self.assertIn('CastTarget', names)
        for n in names:
            self.assertTrue(Server.valid_state(dict(self.STATE, act=n)), n)

class EquipTests(unittest.TestCase):
    def test_valid_equip(self):
        # Format written by SendEquipmentIfNeeded in OblivionLAN.cpp ("%08X").
        self.assertTrue(Server.valid_equip(['0001C3A5', '000229A9']))
        self.assertTrue(Server.valid_equip([]))
        self.assertFalse(Server.valid_equip(['1c3a5']))
        self.assertFalse(Server.valid_equip(['0001c3a5']))
        self.assertFalse(Server.valid_equip('0001C3A5'))
        self.assertFalse(Server.valid_equip(['0001C3A5'] * 33))

class QuestTests(unittest.TestCase):
    def test_valid_quest(self):
        # Format written by CheckLocalQuests in OblivionLAN.cpp ("%08X", "%u").
        self.assertTrue(Server.valid_quest('00022B8E', 10))
        self.assertTrue(Server.valid_quest('00022B8E', 0))
        self.assertFalse(Server.valid_quest('00022b8e', 10))
        self.assertFalse(Server.valid_quest('22B8E', 10))
        self.assertFalse(Server.valid_quest('00022B8E', 256))
        self.assertFalse(Server.valid_quest('00022B8E', 10.0))
        self.assertFalse(Server.valid_quest('00022B8E', True))

    def test_send_quest_tool(self):
        from client.send_quest import quest_message
        self.assertEqual(quest_message('22b8e', 10), {'type': 'quest', 'quest': '00022B8E', 'stage': 10})
        msg = quest_message('00022B8E', 100)
        self.assertTrue(Server.valid_quest(msg['quest'], msg['stage']))
        with self.assertRaises(ValueError):
            quest_message('XYZ', 10)

class NpcTests(unittest.TestCase):
    # Format written by SendNpcSnapshot in OblivionLAN.cpp.
    SNAPSHOT = [['0001C352', 31394, 68350, 3583, 180], ['0001C467', 31400.5, 68000, 3600, -90]]

    def test_valid_npcs(self):
        self.assertTrue(Server.valid_npcs('W0000003C', self.SNAPSHOT))
        self.assertTrue(Server.valid_npcs('I0002C1B4', []))
        self.assertFalse(Server.valid_npcs('W0000003C', [['1C352', 1, 2, 3, 4]]))
        self.assertFalse(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, 3]]))
        self.assertFalse(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, float('nan'), 4]]))
        self.assertFalse(Server.valid_npcs('W0000003C', [self.SNAPSHOT[0]] * 97))

    def test_max_snapshot_fits_line_limit(self):
        import json
        from server.server import MAX_LINE
        big = [['0001C352', -123456, -123456, -12345, -180]] * 64
        line = json.dumps({'type': 'npcs', 'id': 1, 'cell': 'W0000003C', 'list': big}, separators=(',', ':'))
        self.assertLess(len(line) + 1, MAX_LINE)

    def test_npcdead_id(self):
        self.assertTrue(Server.valid_hex_id('0001C352'))
        self.assertFalse(Server.valid_hex_id('0001c352'))

class StatsAndDamageTests(unittest.TestCase):
    # v0.16 formats written by SendPlayerState / SendNpcSnapshot / OnHealthDamageEvent.
    def test_state_stats(self):
        s = dict(ActionTests.STATE, stats=[120, 150, 80, 100, 200, 210])
        self.assertTrue(Server.valid_state(s))
        self.assertFalse(Server.valid_state(dict(s, stats=[1, 2, 3])))
        self.assertFalse(Server.valid_state(dict(s, stats=[1, 2, 3, 4, 5, float('inf')])))
        self.assertFalse(Server.valid_state(dict(s, stats='120')))
        from client.echo_bot import mirror_state
        self.assertEqual(mirror_state(s, 0, 0)['stats'], [120, 150, 80, 100, 200, 210])

    def test_npc_health_and_state(self):
        self.assertTrue(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, 3, 90, 57, 0x115]]))
        self.assertTrue(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, 3, 90, -1]]))
        self.assertFalse(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, 3, 90, 57, 1.5]]))
        self.assertFalse(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, 3, 90, 57, 0x10000]]))
        self.assertFalse(Server.valid_npcs('W0000003C', [['0001C352', 1, 2, 3, 90, 57, 1, 2]]))

    def test_damage(self):
        self.assertTrue(Server.valid_damage(12.5))
        self.assertFalse(Server.valid_damage(0))
        self.assertFalse(Server.valid_damage(-3))
        self.assertFalse(Server.valid_damage(True))
        self.assertFalse(Server.valid_damage(float('nan')))

class SpellHorseLookTests(unittest.TestCase):
    # v0.17 formats written by OnMagicApplyEvent, SendPlayerState and SendLookIfNeeded.
    LOOK = {'race': '00000907', 'hair': '0001DA82', 'eyes': '00027306', 'hlen': 1056964608,
            'hcol': 0x00203040, 'skel': 'Characters/_Male/skeleton.nif',
            'fggs': [0.1] * 50, 'fgga': [-0.2] * 30, 'fgts': [0.0] * 50}

    def test_cast(self):
        self.assertTrue(Server.valid_cast('P', '00012345', '0001C352'))
        self.assertTrue(Server.valid_cast('0001C352', '00012345', 'A'))
        self.assertTrue(Server.valid_cast('P', '00012345', 'P'))
        self.assertTrue(Server.valid_cast('P', '00012345', '-'))  # v0.18: fireball cast forward
        self.assertFalse(Server.valid_cast('X', '00012345', 'P'))
        self.assertFalse(Server.valid_cast('P', '12345', 'P'))
        self.assertFalse(Server.valid_cast('P', '00012345', 'player'))

    def test_horse_state(self):
        s = dict(ActionTests.STATE, horse='000594E7')
        self.assertTrue(Server.valid_state(s))
        self.assertTrue(Server.valid_state(dict(s, horse='')))
        self.assertFalse(Server.valid_state(dict(s, horse='594E7')))
        from client.echo_bot import mirror_state
        self.assertEqual(mirror_state(s, 0, 0)['horse'], '000594E7')

    def test_look(self):
        self.assertTrue(Server.valid_look(self.LOOK))
        self.assertFalse(Server.valid_look(dict(self.LOOK, skel='C:\\x"; Kill')))
        self.assertFalse(Server.valid_look(dict(self.LOOK, fgga=[0.1] * 29)))
        self.assertFalse(Server.valid_look(dict(self.LOOK, fggs=[float('nan')] * 50)))
        self.assertFalse(Server.valid_look(dict(self.LOOK, hlen=-1)))

    def test_look_fits_line_limit(self):
        import json
        from server.server import MAX_LINE
        worst = dict(self.LOOK, skel='x' * 127, fggs=[-9999.1234] * 50, fgga=[-9999.1234] * 30, fgts=[-9999.1234] * 50)
        line = json.dumps(dict(type='look', id=1, **worst), separators=(',', ':'))
        self.assertLess(len(line) + 1, MAX_LINE)

class DamageRelayTests(unittest.IsolatedAsyncioTestCase):
    async def test_hit_and_npcdmg_relayed(self):
        import json
        srv = Server(4)
        listener = await asyncio.start_server(srv.handle, '127.0.0.1', 0)
        port = listener.sockets[0].getsockname()[1]
        try:
            ra, wa = await asyncio.open_connection('127.0.0.1', port)
            wa.write(b'{"type":"hello","name":"Host"}\n'); await wa.drain()
            await asyncio.wait_for(ra.readline(), 2)
            rb, wb = await asyncio.open_connection('127.0.0.1', port)
            wb.write(b'{"type":"hello","name":"Client"}\n'); await wb.drain()
            await asyncio.wait_for(rb.readline(), 2)
            await asyncio.wait_for(ra.readline(), 2)  # join
            wa.write(b'{"type":"hit","to":2,"dmg":12.5}\n'); await wa.drain()
            msg = json.loads(await asyncio.wait_for(rb.readline(), 2))
            self.assertEqual(msg, {'type': 'hit', 'id': 1, 'to': 2, 'dmg': 12.5})
            await asyncio.sleep(0.05)
            wb.write(b'{"type":"npcdmg","ref":"0001C352","dmg":7}\n'); await wb.drain()
            msg = json.loads(await asyncio.wait_for(ra.readline(), 2))
            self.assertEqual(msg, {'type': 'npcdmg', 'id': 2, 'ref': '0001C352', 'dmg': 7})
            wa.close(); wb.close()
            await wa.wait_closed(); await wb.wait_closed()
        finally:
            listener.close(); await listener.wait_closed()

class NpcRelayTests(unittest.IsolatedAsyncioTestCase):
    async def test_npcs_and_death_relayed(self):
        import json
        srv = Server(4)
        listener = await asyncio.start_server(srv.handle, '127.0.0.1', 0)
        port = listener.sockets[0].getsockname()[1]
        try:
            ra, wa = await asyncio.open_connection('127.0.0.1', port)
            wa.write(b'{"type":"hello","name":"Host"}\n'); await wa.drain()
            await asyncio.wait_for(ra.readline(), 2)
            rb, wb = await asyncio.open_connection('127.0.0.1', port)
            wb.write(b'{"type":"hello","name":"Client"}\n'); await wb.drain()
            await asyncio.wait_for(rb.readline(), 2)
            await asyncio.wait_for(ra.readline(), 2)  # join
            snap = {'type': 'npcs', 'cell': 'W0000003C', 'list': NpcTests.SNAPSHOT}
            wa.write((json.dumps(snap) + '\n').encode()); await wa.drain()
            msg = json.loads(await asyncio.wait_for(rb.readline(), 2))
            self.assertEqual((msg['type'], msg['cell'], msg['list']), ('npcs', 'W0000003C', NpcTests.SNAPSHOT))
            wb.write(b'{"type":"npcdead","ref":"0001C352"}\n'); await wb.drain()
            msg = json.loads(await asyncio.wait_for(ra.readline(), 2))
            self.assertEqual(msg, {'type': 'npcdead', 'id': 2, 'ref': '0001C352'})
            wa.close(); wb.close()
            await wa.wait_closed(); await wb.wait_closed()
        finally:
            listener.close(); await listener.wait_closed()

class EquipRelayTests(unittest.IsolatedAsyncioTestCase):
    async def test_equip_relayed(self):
        import json
        srv = Server(4)
        listener = await asyncio.start_server(srv.handle, '127.0.0.1', 0)
        port = listener.sockets[0].getsockname()[1]
        try:
            ra, wa = await asyncio.open_connection('127.0.0.1', port)
            wa.write(b'{"type":"hello","name":"A"}\n'); await wa.drain()
            await asyncio.wait_for(ra.readline(), 2)
            rb, wb = await asyncio.open_connection('127.0.0.1', port)
            wb.write(b'{"type":"hello","name":"B"}\n'); await wb.drain()
            await asyncio.wait_for(rb.readline(), 2)
            await asyncio.wait_for(ra.readline(), 2)  # join of B
            wa.write(b'{"type":"equip","items":["0001C3A5","000229A9"]}\n'); await wa.drain()
            msg = json.loads(await asyncio.wait_for(rb.readline(), 2))
            self.assertEqual(msg, {'type': 'equip', 'id': 1, 'items': ['0001C3A5', '000229A9']})
            wa.close(); wb.close()
            await wa.wait_closed(); await wb.wait_closed()
        finally:
            listener.close(); await listener.wait_closed()

class IntegrationTests(unittest.IsolatedAsyncioTestCase):
    async def test_two_players_state_and_disconnect(self):
        srv = Server(4)
        listener = await asyncio.start_server(srv.handle,'127.0.0.1',0)
        port = listener.sockets[0].getsockname()[1]
        async def connect(name):
            r, w = await asyncio.open_connection('127.0.0.1',port)
            w.write((f'{{"type":"hello","name":"{name}"}}\n').encode())
            await w.drain()
            return r, w
        try:
            ra, wa = await connect('A')
            welcome_a = __import__('json').loads(await asyncio.wait_for(ra.readline(),2))
            self.assertEqual(welcome_a['type'],'welcome')
            rb, wb = await connect('B')
            welcome_b = __import__('json').loads(await asyncio.wait_for(rb.readline(),2))
            self.assertEqual(len(welcome_b['players']),1)
            join = __import__('json').loads(await asyncio.wait_for(ra.readline(),2))
            self.assertEqual(join['type'],'join')
            state={'cell':'Tamriel','x':1,'y':2,'z':3,'yaw':45,'anim':'run'}
            wa.write((__import__('json').dumps({'type':'state','state':state})+'\n').encode()); await wa.drain()
            msg=__import__('json').loads(await asyncio.wait_for(rb.readline(),2))
            self.assertEqual(msg['state'],state)
            wa.close(); await wa.wait_closed()
            left=__import__('json').loads(await asyncio.wait_for(rb.readline(),2))
            self.assertEqual(left['type'],'leave')
            wb.close(); await wb.wait_closed()
        finally:
            listener.close(); await listener.wait_closed()

if __name__ == '__main__': unittest.main()
