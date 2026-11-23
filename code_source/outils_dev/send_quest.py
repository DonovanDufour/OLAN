"""Single-PC test tool: pretend the other player reached a quest stage.

Usage:  py -3 client\\send_quest.py <quest form ID> <stage>
Example (MS02 "Where Spirits Have Lease", stage 10 = first journal entry):
        py -3 client\\send_quest.py 0003636F 10
Quest IDs and stages: quests_list.txt (made by tools\\list_quests.py).
"""
import argparse
import json
import socket
import time


def quest_message(quest, stage):
    quest = quest.strip().upper().rjust(8, '0')
    if len(quest) != 8 or any(c not in '0123456789ABCDEF' for c in quest):
        raise ValueError('quest must be a form ID in hex, e.g. 00022B8E')
    if not 0 <= stage <= 255:
        raise ValueError('stage must be between 0 and 255')
    return {'type': 'quest', 'quest': quest, 'stage': stage}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('quest', help='quest form ID in hex')
    ap.add_argument('stage', type=int)
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--port', type=int, default=28777)
    args = ap.parse_args()
    msg = quest_message(args.quest, args.stage)
    with socket.create_connection((args.host, args.port), timeout=5) as sock:
        sock.sendall(b'{"type":"hello","name":"QuestTest"}\n')
        sock.makefile('r', encoding='utf-8').readline()
        sock.sendall((json.dumps(msg, separators=(',', ':')) + '\n').encode())
        time.sleep(0.5)  # let the relay forward it before we leave
    print(f"Sent quest {msg['quest']} stage {msg['stage']}. Check [QUEST] lines in OblivionLAN_plugin.log.")


if __name__ == '__main__':
    main()
