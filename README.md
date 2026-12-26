# OblivionLAN

Co-op LAN / online for **The Elder Scrolls IV: Oblivion** (2006, 1.2.0.416), 2 to 4 players, each on
their own PC with their own copy of the game. An xOBSE plugin plus a small Python relay server.

## Layout

| Folder | What it is |
| --- | --- |
| `OBSE/`, `Menus/` | The release files to copy into `Oblivion\Data` (DLL 0.56, ini, HUD menus) |
| `OblivionLAN_Server/` | The relay server (`server.py`, Python 3.8+, standard library only) |
| `code_source/plugin/` | The plugin source (`OblivionLAN.cpp`, 0.56, which includes the unreleased 0.53) |
| `code_source/outils_dev/` | Test tools: fake second player, server tests, quest lister |
| `code_source/notes_dev/` | Development notes |

Player documentation: `OblivionLAN_Readme.txt` (EN), `OblivionLAN_LisezMoi.txt` (FR),
`EASY_INSTALL_Step_by_step.txt`, `INSTALLATION_FACILE_pas_a_pas.txt`, changelog in `OblivionLAN_Changelog.txt`.

## Building the plugin

1. Visual Studio 2022 or later with **Desktop development with C++**.
2. The xOBSE source (https://github.com/llde/xOBSE) unpacked into `code_source/xOBSE-master`
   (not stored in this repository).
3. Run `code_source/plugin/compiler.cmd`: the DLL is written to `code_source/plugin/build/`.

## History

The original source was lost with the old PC and recovered on 2026-11-23 from the Claude Code
history of that PC: the last full copy of `OblivionLAN.cpp`, then every later patch replayed in order.
Rebuilt, it gives a DLL with the same 378 text strings, exports and imports as the released 0.52.
