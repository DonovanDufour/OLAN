OblivionLAN v0.56 - LAN / online co-op for The Elder Scrolls IV: Oblivion (2006)
================================================================================

OblivionLAN is an xOBSE plugin plus a small relay server. Two to four players,
each on their own PC with their own copy of the game, meet in the same world:
you see the other players move, fight, cast, ride, sit and die; NPCs, doors,
chests, loot, quest stages, time and weather are kept in sync.

This is a hobby project in active development. Expect rough edges.


REQUIREMENTS (every PC)
-----------------------
- Oblivion 1.2.0.416 (GOG or Steam). NOT Oblivion Remastered.
- xOBSE 22.x or newer (https://github.com/llde/xOBSE), started with obse_loader.exe.
- The SAME mods, same load order and same OblivionLAN.dll on every PC.
- The host PC also needs Python 3.8+ (https://www.python.org, tick "Add to PATH").
- Network: same LAN, or a virtual LAN (Radmin VPN, Hamachi, ZeroTier...), or the
  host forwards port 28777 TCP and UDP.


INSTALLATION
------------
1. Copy the folders OBSE and Menus from this archive into your Oblivion\Data folder, so that
   you get  Data\OBSE\Plugins\OblivionLAN.dll ,  Data\OBSE\Plugins\OblivionLAN.ini
   and  Data\Menus\OblivionLAN\marker.xml  and  subtitle.xml
   (a mod manager can install the archive as a normal mod).
2. Edit Data\OBSE\Plugins\OblivionLAN.ini on each PC:
     HOST  : Server=127.0.0.1   Role=host    Name=<your name>
     CLIENT: Server=<host IP>   Role=client  Name=<your name>
   The host's IP is its LAN address (ipconfig -> IPv4) or its VPN address.
3. HOST only: copy the folder OblivionLAN_Server anywhere and, before playing,
   double-click Start_Server.bat. Keep the window open. Allow port 28777 (TCP and
   UDP) inbound in the Windows firewall for Python when asked.


PLAYING
-------
1. Host: start the server, then Oblivion with obse_loader.exe, load a save.
2. Clients: start Oblivion with obse_loader.exe, load a save in the SAME place
   (same cell: the plugin cannot show a player who is somewhere else).
3. The connection is automatic (AutoConnect=1). The other players appear as
   NPCs that look like their character (race, hair, equipment, level).
4. Console commands (key above Tab): OLANConnect, OLANDisconnect, OLANPeers
   (who is connected), OLANBind (use the selected NPC as the avatar), OLANUnbind.

Saving: you may save, but the avatars and NPC copies are temporary objects that
the plugin removes when a save is loaded. Keep a backup of your saves.


WHAT IS SYNCHRONISED
--------------------
- Players: position, movement, sneaking, weapon drawn, attacks, blocks, bow and
  arrows, spells (with effects), jumping, swimming, death, riding (same horse),
  sitting and sleeping on furniture, appearance, equipment, level/attributes,
  an icon above the head while talking to an NPC or trading, a badge with the
  player's name drawn on the screen above the head ([Marker] in the ini).
- NPC lines: what an NPC says to a player is shown to the other players as a subtitle
  (NPC name and line), and the line's voice is played on the same NPC when it is near
  them ([Dialogue] Share, Subtitles, Voice in the ini).
- Revive: a player who would die goes down instead; another player gets them up by
  standing next to them for 3 seconds. Without help in time, the usual death follows
  ([Coop] Revive, ReviveTime in the ini).
- Waiting and sleeping need the other players' agreement, since the clock is shared: they
  agree by opening their own wait menu ([Coop] WaitAgree).
- Sneaking: the other players never detect you, so the sneak eye stays closed next to a
  teammate ([Coop] SneakPastPlayers).
- NPCs and creatures: the host drives them, clients see them move and fight;
  the player who hits an NPC drives it (it fights that player back); deaths;
  guards coming for the player with a bounty (bounty shared).
- World: time of day, date, weather; doors and locks; chests, bodies and other
  containers; items picked up or dropped; traps, levers and quest activators;
  quest stages (the furthest stage wins, catch-up when a player joins).
- Player-made potions, spells and enchanted items.
- Inventory, stats, magic, map and book menus do not pause the world
  ([Game] RealTimeMenus=0 to go back to the vanilla pause).

Not synchronised (yet): dialogue, NPC disposition, quest script variables,
each player's own inventory and spells (each keeps his own), crimes other than
the bounty amount, arena fights work best if both players register.


TROUBLESHOOTING
---------------
- Updating: keep your own OblivionLAN.ini. The one in the archive says Role=host: if it replaces a
  client's ini there are two hosts, and enemies you cannot see hurt you.
- The log is Oblivion\OblivionLAN_plugin.log. Look for [NET] (connection),
  [PATCH] (the engine patches applied: 2, or 3 with AllowSecondInstance), [AVATAR] waiting: ... (why the other
  player is not shown). Set [Log] Verbose=1 and send the logs of both PCs with
  any bug report.
- "player N has version X, you have Y": put the same DLL on every PC.
- "N does not have the same mods as you": the PCs must load the same mods in the same
  order (same .esp/.esm files, same load order). The log lists the differences ([MODS]).
- Cannot connect: server started? IP correct? Port 28777 TCP+UDP open on the
  host's firewall? Same VPN network?
- The other player is invisible: you must be in the same cell (same interior,
  same worldspace area), within [Sync] MaxDistance.
- Slow game: send the log too. Its [PERF] lines, once a minute, give the time per frame and
  the part taken by the plugin.
- Crash: send OblivionLAN_plugin.log, it contains a [CRASH] block.


CREDITS
-------
xOBSE team (plugin interface), the OBSE and UESP communities for the
reverse engineering documentation.
Oblivion is a trademark of Bethesda Softworks. This mod is not affiliated.

License: MIT, Copyright (c) 2026 DonovanDufour. You may use, change and share this
mod if you keep the copyright and license text (https://opensource.org/license/mit).
It comes without any warranty. A link to the original page is appreciated, not required.
The license covers OblivionLAN only, not Oblivion or xOBSE, which belong to their owners.
