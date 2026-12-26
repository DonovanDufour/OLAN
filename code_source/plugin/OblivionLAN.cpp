// OblivionLAN v0.20 - multiplayer co-op sync (avatars, NPCs, world, objects, quests), Windows x86 xOBSE, Oblivion 1.2.0.416 only.
//
// What is new compared to v0.9:
//  - A per-frame xOBSE task (game thread) sends the local player state and moves
//    the bound test NPC automatically. No .esp / Construction Set script needed.
//  - The NPC is moved with the engine's own console commands (SetPos / SetAngle /
//    MoveTo) through OBSEConsoleInterface::RunScriptLine2, never by writing memory.
//  - Server address, player name and rates come from Data\OBSE\Plugins\OblivionLAN.ini.
//  - Each state carries a cell key (interior cell or exterior worldspace), so the
//    avatar is only moved when both players are in the same place.
//  - Remote players are tracked per id; the avatar follows the lowest active id.
//
// Threads: the reader thread only touches sockets, strings and the peer table.
// Every game-object access happens on the game thread (commands and the task).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h> // v0.34: module range in the crash log
#pragma comment(lib, "psapi.lib")
#include <cstdio>
#include <share.h>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <cstdarg>
#include <cctype>
// The xOBSE headers assume these are already included.
#include <string>
#include <map>
#include <fstream>
#include <type_traits>
#include <algorithm>
#include <set>
#include <vector>
#include "common/ITypes.h"
#include "obse/PluginAPI.h"
#include "obse/GameObjects.h"
#include "obse/GameForms.h"
#include "obse/GameTiles.h" // v0.40: HUD badge tiles
#pragma comment(lib, "Ws2_32.lib")

#define OLAN_VERSION_STR "0.56"
static const UInt32 kOblivion_1_2_416 = 0x010201A0;
// Same address the xOBSE SDK uses for this exact game version (GameObjects.cpp).
// Only used after OBSEPlugin_Query has confirmed the game version.
static PlayerCharacter** const kThePlayerAddr = (PlayerCharacter**)0x00B333C4;
// Also copied from the SDK (GameAPI.cpp) for 1.2.416.
typedef TESForm* (*_LookupFormByID)(UInt32 id);
static const _LookupFormByID kLookupFormByID = (_LookupFormByID)0x0046B250;
typedef void* (*_GetGlobalScriptStateObj)(void);
static const _GetGlobalScriptStateObj kGetGlobalScriptStateObj = (_GetGlobalScriptStateObj)0x00585C10;
// Actor::EquipItem / Actor::UnequipItem addresses from the SDK (GameObjects.cpp);
// xOBSE itself calls them this way (InventoryReference.cpp).
static const UInt32 kActor_EquipItem = 0x005FAEA0;
static const UInt32 kActor_UnequipItem = 0x005F2E70;

// ---------------------------------------------------------------- state
static CRITICAL_SECTION g_lock;
static bool g_lockReady = false;
static SOCKET g_socket = INVALID_SOCKET;
static HANDLE g_reader = nullptr;
static volatile LONG g_stop = 0;
static volatile LONG g_readerAlive = 0;
static bool g_wsa = false;

static OBSEConsoleInterface* g_console = nullptr;
static OBSETasks2Interface* g_tasks = nullptr;
static OBSEMessagingInterface* g_messaging = nullptr;
static PluginHandle g_pluginHandle = kPluginHandle_Invalid;
static Task<void>* g_tickTask = nullptr;
static bool g_inGame = false;          // a save is loaded (game thread only)

// config (loaded once at plugin load)
static char g_cfgServer[64] = "127.0.0.1";
static int g_cfgPort = 28777;
static char g_cfgName[25] = "OblivionGOG";
static DWORD g_cfgSendMs = 100;
static DWORD g_cfgApplyMs = 33;
static float g_cfgMaxDistance = 4000.0f;
static bool g_cfgAutoConnect = false;
static bool g_cfgRestrainAvatar = true;
// v0.20 options: [Log] Verbose, [World] Sync, [Objects] Sync, [Quests] CatchUp, [Network] Udp,
// [Sync] DirectMove (engine calls instead of console SetPos)
static bool g_cfgVerbose = false;
static bool g_cfgWorldSync = true;
static bool g_cfgObjectSync = true;
static bool g_cfgQuestCatchUp = true;
static bool g_cfgUdp = true;
// v0.48 [Coop]. Revive=1: a player who would die goes down instead and another player gets them up
// by standing next to them; after ReviveTime seconds without help the game's own death follows.
// WaitAgree=1: waiting and sleeping need the other players' agreement (they open their wait menu).
static bool g_cfgRevive = true;
static int g_cfgReviveTime = 45;
static bool g_cfgWaitAgree = true;
// v0.54 [Coop] SneakPastPlayers=1: the other players' avatars never detect our player (the sneak
// eye stayed open next to a teammate, whose avatar is an NPC of this game).
static bool g_cfgSneakPastPlayers = true;
static bool g_localDown = false;        // our player is down, waiting for a revive (game thread)
static volatile LONG g_reviveBy = 0;     // reader -> game: id of the player who revived us
static volatile LONG g_waitAskFrom = 0;  // reader -> game: id of a player who wants to wait or sleep
static volatile LONG g_serverSigs = 0;   // 1 = the relay server is 0.48 or newer and passes these signals on
static volatile LONG g_waitOkFrom = 0;   // reader -> game: id of a player who agreed to our wait
// v0.52 [Mods] Warn=1: the players' mod lists are compared. Each PC sends the CRC-32 of each loaded
// mod file name (lower case), in load order; a PC whose list differs is named on screen. Two testers
// had different load orders: quests, NPCs and objects of the shifted mods did not match.
static bool g_cfgModsWarn = true;
static volatile LONG g_modsDirty = 1;     // send our mod list (connected, or a player joined)
static volatile LONG g_serverMods = 0;    // 1 = the relay server is 0.52 or newer and passes mod lists on
static std::map<UInt32, std::vector<UInt32>> g_peerMods; // g_lock: player -> their list
static void ShowInGameMessage(const char* text);
static void RunConsoleLine(const char* line); // v0.53
static bool PlayerWithin(TESObjectREFR* r, float dist);
// v0.47 [PvP]: players and each other. Damage=0: players cannot hurt each other. Crime=0: hitting
// another player is not a crime (no bounty, no guards). Both default to 1 (the game's behaviour).
static bool g_cfgPvpDamage = true;
static bool g_cfgPvpCrime = true;
static UInt32 g_pvpHitAvatar = 0;      // avatar our player attacked last (set by the engine hooks)
static DWORD g_pvpHitTick = 0;
static UInt32 g_pvpDispelAvatar = 0;   // avatar to free from our last hostile spell (Damage=0)
static UInt32 g_lastLocalSpell = 0;    // last spell our player cast
static DWORD g_lastLocalSpellTick = 0;
// A health drop of this avatar right after our own player attacked it: not an NPC's hit.
static bool PvpOwnHit(UInt32 avatar, DWORD now) {
    return !g_cfgPvpDamage && avatar && g_pvpHitAvatar == avatar && (DWORD)(now - g_pvpHitTick) < 1500;
}
static bool g_cfgSmoothWeapon = true; // v0.46 [Sync] SmoothWeapon: draw/sheathe moves the weapon like the engine does, no 3D rebuild
static bool g_cfgDirectMove = true;
// [Avatar] Auto=1: the other player's avatar is created automatically (no OLANBind).
// Default bases: unused Oblivion.esm test NPCs without script or faction
// (TestIMMale 000245A6, Imperial man; TestKKWoman 00023188, Imperial woman).
static bool g_cfgAutoAvatar = true;
static UInt32 g_cfgAvatarMale = 0x000245A6;
static UInt32 g_cfgAvatarFemale = 0x00023188;
static int g_cfgHorseMode = 1;      // v0.20 [Avatar] Horse: 0 none, 1 engine mount, 2 horse beside the avatar
static bool g_cfgRealTimeMenus = true;
static bool g_cfgShareSpeech = true;
static int g_cfgSubtitles = 1;   // v0.45 [Dialogue] Subtitles: 0 off, 1 conversations + NPCs loaded here, 2 every line
static bool g_cfgVoice = true;   // v0.45 [Dialogue] Voice: the line's voice file is played on the same NPC here
static int g_cfgSubtitleY = 66;  // v0.45 [Dialogue] SubtitleY: height of the subtitle, percent of the screen from the top
static bool g_cfgSyncDifficulty = true;
static bool g_cfgHudMarker = true, g_cfgHudMarkerName = true; // v0.40 [Marker] HUD / Name: badge on the HUD above the other players  // v0.37 [Game] SyncDifficulty: the host's difficulty slider applies to everyone
static volatile LONG g_diffPending = 0;  // 1 = a value from the host waits in g_diffValue (reader thread -> game thread)
static float g_diffValue = 0;     // v0.36 [Dialogue] Share: NPC lines said to a player are heard by the others
static bool g_cfgSecondInstance = false; // v0.31 [Game] AllowSecondInstance: two Oblivion windows on one PC (tests)
static DWORD g_localAttackTick = 0;    // v0.22: last attack animation started by our player
// v0.25 [Icons]: statics shown above an avatar while its player talks / trades with an NPC
static UInt32 g_cfgIconTalk = 0x0006E625;   // GiantCrystalBall (Clutter\MagesGuild\CrystalBall01.NIF)
static UInt32 g_cfgIconTrade = 0x0004152B;  // Se03TreasurePile (Clutter\CoinBundle.NIF)
static float g_cfgIconScale = 0.5f, g_cfgIconTradeScale = 0.2f;
// v0.38 [Icons] Player: a glowing marker kept above every other player's head all the time (0 = none).
static int g_hudMarkerState = 0;             // v0.40: 0 untried, 1 badges work, -1 the xml could not be read
static UInt32 g_cfgIconPlayer = 0x00012D15;  // SE32WelkyndStone (Clutter\SE32WelkydStoneGhostly.NIF): a ghostly blue stone
static float g_cfgIconPlayerScale = 0.5f; // v0.39: 200 % was far too big
static bool ReadLocalSit(TESObjectREFR* a, int* state, UInt32* furn, int* marker); // v0.23
static TESObjectREFR* LookupRef(UInt32 id);
static TESObjectREFR* LookupActor(UInt32 id);
static void RemoveAvatarIcon();
static int AvatarWeaponOut(TESObjectREFR* a, int out); // v0.41: used by the equipment sync // v0.25
static int MoveWeapon(TESObjectREFR* a, bool out);      // v0.46: used by the equipment sync

// Menu state (Oblivion.exe 1.2.416): IsMenuMode 0x578F60, id of the menu on top 0x578FE0.
typedef bool (__cdecl* _IsMenuMode)(void);
static const _IsMenuMode kIsMenuMode = (_IsMenuMode)0x00578F60;
typedef int (__cdecl* _GetTopMenuID)(void);
static const _GetTopMenuID kGetTopMenuID = (_GetTopMenuID)0x00578FE0;
static int TopMenuSafe() { // id of the menu on top, 0 in game mode
    __try { return kIsMenuMode() ? kGetTopMenuID() : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
enum : int {
    kMenu_Inventory = 0x3EA, kMenu_Stats = 0x3EB, kMenu_Container = 0x3F0, kMenu_Dialog = 0x3F1,
    kMenu_Magic = 0x3FE, kMenu_Map = 0x3FF, kMenu_Negotiate = 0x401, kMenu_Book = 0x402, kMenu_Training = 0x404,
    kMenu_Unk40B = 0x40B, kMenu_SigilStone = 0x40D, kMenu_Repair = 0x40E, kMenu_Persuasion = 0x40F, kMenu_Unk419 = 0x419,
};
static char g_iniPath[MAX_PATH] = {};

// peers (written by reader thread, read by game thread, guarded by g_lock)
struct PeerState {
    UInt32 id;
    bool active;
    char name[32];          // v0.40: shown on the HUD badge
    bool hasState;
    float x, y, z, yaw;
    char cell[16];
    DWORD tick;
    // previous sample, for interpolation between the last two positions
    float prevX, prevY, prevZ, prevYaw;
    DWORD prevTick;
    char anim[16];          // idle, walk, run, back, runback, left, right, runleft, runright
    // v0.15: last combat/magic action started (animation group name), its counter, and flags
    char act[24];
    int actSeq;
    int flags;              // kFlag_Sneak | kFlag_Weapon | kFlag_Acting | kFlag_Female
    // v0.16: health, max health, magicka, max magicka, fatigue, max fatigue
    float stats[6];
    bool hasStats;
    UInt32 horse;           // v0.17: base form of the horse the player rides (0 = on foot)
    UInt32 horseRef;        // v0.20: that horse's reference (0 if spawned on that PC only)
    UInt32 furniture;       // v0.23: chair/bench/bed the player sits or lies on (0 = none)
    int furMarker;          // v0.23: marker of that furniture in use
    int sitState;           // v0.23: 3/4 sitting, 8/9 sleeping
    int menu;               // v0.25: id of the menu that player has open (0 = none)
    UInt32 lastSeq;         // v0.20: newest state counter (UDP packets can arrive out of order)
    float pitch;            // v0.20: rotX in degrees (bow aim)
    int arrowSeq;           // v0.20: +1 per arrow fired
    char ver[16];           // v0.20: plugin version of that player
    // v0.20 character sheet: level, 8 attributes + 21 skills, gold, scale, bounty
    int level;
    float av[29];
    int gold, bounty;
    float scale;
    bool hasSheet;
    unsigned sheetVersion;
    // equipment last announced by this peer (form IDs)
    UInt32 equip[32];
    int equipCount;
    bool hasEquip;
    unsigned equipVersion;
};
static const int kMaxPeers = 8;
static PeerState g_peers[kMaxPeers] = {};
static UInt32 g_myId = 0;
static UInt32 g_followPeerId = 0;          // v0.20: the player this avatar belongs to (0 = lowest id)
static unsigned g_receivedStates = 0;
static char g_lastPeerState[4096] = {};

// avatar (game thread only)
static UInt32 g_boundActorRef = 0;
static bool g_autoApply = true;
static bool g_needMoveTo = false;
static char g_lastLocalCell[16] = {};
static float g_lastApplied[4] = {};
static DWORD g_lastApplyTick = 0;
static DWORD g_lastMoveToTick = 0;
static int g_lastSentEquipCount = -1;   // -1 = equipment not announced yet
static bool g_questBaselineReady = false; // false = next quest scan only records stages

// quest stages received from peers, applied on the game thread
struct QuestUpdate { UInt32 quest; UInt8 stage; UInt32 peer; };
static QuestUpdate g_questQueue[512];
static int g_questQueueCount = 0;

// NPC sync: the host sends the NPCs around its player, the client puppets them.
enum NpcRole { kNpc_Off, kNpc_Host, kNpc_Client };
static NpcRole g_cfgNpcRole = kNpc_Off;
static DWORD g_cfgNpcSendMs = 100;
static int g_cfgNpcMax = 64;
static float g_cfgNpcRange = 4000.0f;

// hp: current health on the host (-1 = not sent); st: action index + 1 (0 = none) | weapon out << 8
// base (v0.20): base form the host's actor really uses (leveled creature result, spawned NPC)
struct NpcEntry { UInt32 ref; float x, y, z, yaw; float hp; int st; UInt32 base; };
static const int kMaxNpcs = 96;
struct NpcSnapshot {                       // guarded by g_lock
    NpcEntry entries[kMaxNpcs];
    int count;
    char cell[16];
    unsigned seq;
    UInt32 peer;                            // the player whose snapshot this is
    DWORD tick;
    unsigned applied;                       // game thread: last seq applied
};
static NpcSnapshot g_hostSnap = {};        // the host's NPCs (clients follow them)
static NpcSnapshot g_claimSnap = {};       // v0.20: NPCs a client took over (the host follows them)
static UInt32 g_npcDeadQueue[64];          // deaths reported by the other player (guarded by g_lock)
static int g_npcDeadQueueCount = 0;
// v0.36: NPC lines said to another player (guarded by g_lock): peer, speaker (host id), topic
// v0.45: the line itself travels (NPC name, text, voice file), not the topic.
struct SayEvent { UInt32 peer, speaker, emo, emov, conv; char name[48]; char text[404]; char voice[200]; };
static SayEvent g_sayQueue[16];
static int g_sayQueueCount = 0;
// v0.16 damage received from the other PC (guarded by g_lock): ref 0x14 = our own player
struct DamageEvent { UInt32 ref; float dmg; UInt32 from; };
static DamageEvent g_damageQueue[64];
static int g_damageQueueCount = 0;
// v0.17 spells cast on the other PC (guarded by g_lock). caster/target: "P" = that player,
// "A" = that player's avatar of us (= our player), else a reference ID in hex.
struct CastEvent { char caster[12]; char target[12]; UInt32 spell; UInt32 peer; };
static CastEvent g_castQueue[32];
static int g_castQueueCount = 0;

// v0.20 world: game time and weather (guarded by g_lock)
struct WorldState { double hour, daysPassed, timeScale; int day, month, year; UInt32 weather; char cell[16];
                    bool authority; UInt32 peer; unsigned version; };
static WorldState g_rxWorld = {};
// v0.20 objects (guarded by g_lock): doors/locks, containers, picked-up and dropped items
struct ObjEvent { UInt32 ref; int open; int lock; int fire; };
static std::vector<ObjEvent> g_objQueue;
struct ContEvent { UInt32 ref; std::vector<std::pair<UInt32, int>> items; };
static std::vector<ContEvent> g_contQueue;
struct TakeEvent { UInt32 peer, ref, owner; };
static std::vector<TakeEvent> g_takeQueue;
struct DropEvent { UInt32 peer, item, ref; int count; float x, y, z; };
static std::vector<DropEvent> g_dropQueue;
// v0.20 potions/spells/enchanted items made by players (guarded by g_lock)
struct MadeFx { UInt32 code, mag, area, dur, range, av; };
struct MadeForm {
    UInt32 peer, id, base, orig, origId;
    char kind[8];                 // potion, spell, ench
    char name[64];
    char model[128], icon[128];
    UInt32 etype, charge, cost, stype, level, sflags, value;
    float weight;
    int fxCount;
    MadeFx fx[8];
    UInt32 enchId;                // ench: the enchantment form's ID on that PC
};
static std::vector<MadeForm> g_madeQueue;              // guarded by g_lock
static volatile LONG g_madeResetPending = 0;           // a player joined: describe our made forms again
static volatile LONG g_catchUpPending = 0;       // a player joined: share all quest stages
static volatile LONG g_udpToken = 0;             // from the welcome, identifies our UDP packets
static volatile LONG g_udpOk = 0;                // the server answered over UDP

// v0.17 appearance of a player character (race, hair, eyes, face). Face = the three FaceGen
// coefficient lists of TESNPC (geometry symmetric 50, asymmetric 30, texture 50).
static const int kFaceCounts[3] = {50, 30, 50};
struct PlayerLook {
    UInt32 race, hair, eyes, hairLength, hairColor;
    char skeleton[128];
    float face[3][50];
    unsigned version;           // +1 at each new look received
};
static std::map<UInt32, PlayerLook> g_peerLooks; // by peer id (guarded by g_lock)
static volatile LONG g_lookDirty = 1;            // send our look again (new player joined)
static UInt32 g_lookAppliedPeer = 0;              // look last given to the avatar (game thread)
static unsigned g_lookAppliedVersion = 0;

static bool g_cfgQuestSync = true;
static UInt32 g_cfgQuestExclude[64];
static int g_cfgQuestExcludeCount = 0;
// v0.35 [Quests] ExcludeScenes=1: quests that are a scripted scene around the player, driven by its own
// dialogue (not shared): a stage received from another PC would skip the scene here.
static bool g_cfgExcludeScenes = true;
static const UInt32 kSceneQuests[] = {
    0x0002466E, // Charactergen: the prison cell and the Emperor
    0x0001E723, // MQ01 Tutorial: the escape through the sewers
    0x000133BF, // SE01Door: the Strange Door in Niben Bay (Haskill, the waiting-room walls)
};
static unsigned g_moveToCount = 0;
static DWORD g_lastSendTick = 0;
static char g_lastSkipReason[96] = {};
static volatile LONG g_twoHosts = 0;   // v0.55: another PC shares its NPCs while we are the host
static volatile bool g_serverIsLocal = true;
static const char* volatile g_step = "idle";   // v0.20: plugin step in progress (written on a crash)

// ---------------------------------------------------------------- logging
// v0.56: the file stays open. Opening and closing it for every line took about 0.3 ms (measured on
// this PC: 286 us, against 9 us), on the game thread and with the lock held. Each line is still
// handed to Windows at once (fflush), so nothing is lost when the game crashes.
static FILE* g_logFile = nullptr;
static void WriteLog(const char* message) {
    if (g_lockReady) EnterCriticalSection(&g_lock);
    if (!g_logFile) g_logFile = _fsopen("OblivionLAN_plugin.log", "a", _SH_DENYNO); // readable while we play
    if (g_logFile) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_logFile, "%02d:%02d:%02d %s\n", t.wHour, t.wMinute, t.wSecond, message);
        if (fflush(g_logFile) != 0) { fclose(g_logFile); g_logFile = nullptr; } // opened again at the next line
    }
    if (g_lockReady) LeaveCriticalSection(&g_lock);
}

static void LogF(const char* fmt, ...) {
    char line[1024];
    va_list args;
    va_start(args, fmt);
    vsprintf_s(line, fmt, args);
    va_end(args);
    WriteLog(line);
}

// v0.20: details written only with [Log] Verbose=1 (the log stays small otherwise).
// v0.55: without Verbose the last ones are kept in memory, and written only if the game crashes.
static char g_recent[64][160];
static volatile LONG g_recentNext = 0;
static void Remember(const char* fmt, ...) {
    UInt32 i = (UInt32)InterlockedIncrement(&g_recentNext) - 1;
    char* line = g_recent[i % 64];
    va_list args;
    va_start(args, fmt);
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = _snprintf_s(line, sizeof(g_recent[0]), _TRUNCATE, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    if (n > 0) _vsnprintf_s(line + n, sizeof(g_recent[0]) - n, _TRUNCATE, fmt, args);
    va_end(args);
}
#define LogV(...) do { if (g_cfgVerbose) LogF(__VA_ARGS__); else Remember(__VA_ARGS__); } while (0)

// A log above 5 MB is renamed to .old when the game starts.
static void RotateLog() {
    if (g_logFile) { fclose(g_logFile); g_logFile = nullptr; } // an open file cannot be renamed
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExA("OblivionLAN_plugin.log", GetFileExInfoStandard, &a) &&
        (a.nFileSizeHigh || a.nFileSizeLow > 5u * 1024 * 1024)) {
        DeleteFileA("OblivionLAN_plugin.log.old");
        MoveFileA("OblivionLAN_plugin.log", "OblivionLAN_plugin.log.old");
    }
}

// Log a skip reason only when it changes, so a per-frame task does not flood the log.
static void LogSkip(const char* reason) {
    if (strcmp(reason, g_lastSkipReason) == 0) return;
    strcpy_s(g_lastSkipReason, reason);
    LogF("[AVATAR] waiting: %s", reason);
}

// v0.54: the two HUD files are written by the plugin when they are missing. A PC that got only the
// OBSE folder had no Data\Menus\OblivionLAN: no name badge above the other players (only the small
// 3D marker, without a name and seen only up close), and the NPC lines went to the corner messages.
static const char kMarkerXml[] =
    "<!-- OblivionLAN: badge drawn on the HUD above every other player (written by the plugin). -->\r\n"
    "<rect name=\"OLAN_marker\">\r\n"
    "\t<locus> &true; </locus>\r\n\t<visible> &false; </visible>\r\n\t<depth> 20 </depth>\r\n"
    "\t<x> 0 </x>\r\n\t<y> 0 </y>\r\n\t<alpha> 255 </alpha>\r\n"
    "\t<image name=\"OLAN_marker_icon\">\r\n"
    "\t\t<filename> Menus\\Icons\\Armor\\TownGuardAn\\shield.dds </filename>\r\n"
    "\t\t<zoom> -1 </zoom>\r\n\t\t<width> 36 </width>\r\n\t\t<height> 36 </height>\r\n"
    "\t\t<x> -18 </x>\r\n\t\t<y> -46 </y>\r\n\t\t<depth> 1 </depth>\r\n\t\t<alpha> 230 </alpha>\r\n"
    "\t</image>\r\n"
    "\t<text name=\"OLAN_marker_text\">\r\n"
    "\t\t<font> 3 </font>\r\n\t\t<string> 1 </string>\r\n"
    "\t\t<red> 255 </red>\r\n\t\t<green> 255 </green>\r\n\t\t<blue> 255 </blue>\r\n"
    "\t\t<justify> &center; </justify>\r\n\t\t<x> 0 </x>\r\n\t\t<y> -36 </y>\r\n\t\t<depth> 2 </depth>\r\n"
    "\t</text>\r\n"
    "</rect>\r\n";
static const char kSubtitleXml[] =
    "<!-- OblivionLAN: subtitle of the NPC lines of the other players' conversations (written by the plugin). -->\r\n"
    "<rect name=\"OLAN_subtitle\">\r\n"
    "\t<locus> &true; </locus>\r\n\t<visible> &false; </visible>\r\n\t<depth> 30 </depth>\r\n"
    "\t<x> 0 </x>\r\n\t<y> 0 </y>\r\n\t<alpha> 255 </alpha>\r\n"
    "\t<text name=\"OLAN_subtitle_text\">\r\n"
    "\t\t<font> 2 </font>\r\n\t\t<string> 1 </string>\r\n"
    "\t\t<red> 255 </red>\r\n\t\t<green> 255 </green>\r\n\t\t<blue> 255 </blue>\r\n\t\t<alpha> 255 </alpha>\r\n"
    "\t\t<justify> &center; </justify>\r\n\t\t<wrapwidth> 720 </wrapwidth>\r\n"
    "\t\t<x> 0 </x>\r\n\t\t<y> 0 </y>\r\n\t\t<depth> 2 </depth>\r\n"
    "\t</text>\r\n"
    "</rect>\r\n";
static void EnsureMenuFile(const char* gameDir, const char* name, const char* text) {
    char dir[MAX_PATH], path[MAX_PATH];
    sprintf_s(dir, "%sData\\Menus", gameDir ? gameDir : "");
    CreateDirectoryA(dir, nullptr);
    strcat_s(dir, "\\OblivionLAN");
    CreateDirectoryA(dir, nullptr);
    sprintf_s(path, "%s\\%s", dir, name);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "wb") != 0 || !f) { LogF("[HUD] %s is missing and could not be written", path); return; }
    fwrite(text, 1, strlen(text), f);
    fclose(f);
    LogF("[HUD] Data\\Menus\\OblivionLAN\\%s was missing: written", name);
}

// ---------------------------------------------------------------- config
static void LoadConfig(const char* gameDir) {
    sprintf_s(g_iniPath, "%sData\\OBSE\\Plugins\\OblivionLAN.ini", gameDir ? gameDir : "");
    EnsureMenuFile(gameDir, "marker.xml", kMarkerXml);     // v0.54
    EnsureMenuFile(gameDir, "subtitle.xml", kSubtitleXml);
    if (GetFileAttributesA(g_iniPath) == INVALID_FILE_ATTRIBUTES) {
        // First run: write a default file so players can see what to edit.
        WritePrivateProfileStringA("Network", "Server", "127.0.0.1", g_iniPath);
        WritePrivateProfileStringA("Network", "Port", "28777", g_iniPath);
        WritePrivateProfileStringA("Network", "Name", "OblivionGOG", g_iniPath);
        WritePrivateProfileStringA("Network", "AutoConnect", "0", g_iniPath);
        WritePrivateProfileStringA("Sync", "SendHz", "10", g_iniPath);
        WritePrivateProfileStringA("Sync", "ApplyHz", "30", g_iniPath);
        WritePrivateProfileStringA("Sync", "MaxDistance", "4000", g_iniPath);
        WritePrivateProfileStringA("Sync", "RestrainAvatar", "1", g_iniPath);
    }
    GetPrivateProfileStringA("Network", "Server", "127.0.0.1", g_cfgServer, sizeof(g_cfgServer), g_iniPath);
    g_cfgPort = (int)GetPrivateProfileIntA("Network", "Port", 28777, g_iniPath);
    if (g_cfgPort <= 0 || g_cfgPort > 65535) g_cfgPort = 28777;

    char rawName[64] = {};
    GetPrivateProfileStringA("Network", "Name", "OblivionGOG", rawName, sizeof(rawName), g_iniPath);
    // Keep the name JSON-safe without an escaper: letters, digits, '_' and '-' only.
    size_t n = 0;
    for (const char* c = rawName; *c && n < sizeof(g_cfgName) - 1; ++c)
        if (isalnum((unsigned char)*c) || *c == '_' || *c == '-') g_cfgName[n++] = *c;
    g_cfgName[n] = 0;
    if (!n) strcpy_s(g_cfgName, "OblivionGOG");

    g_cfgAutoConnect = GetPrivateProfileIntA("Network", "AutoConnect", 0, g_iniPath) != 0;
    int sendHz = (int)GetPrivateProfileIntA("Sync", "SendHz", 10, g_iniPath);
    int applyHz = (int)GetPrivateProfileIntA("Sync", "ApplyHz", 30, g_iniPath);
    sendHz = sendHz < 1 ? 1 : (sendHz > 30 ? 30 : sendHz);     // server rate-limits at 30/s
    applyHz = applyHz < 1 ? 1 : (applyHz > 30 ? 30 : applyHz);
    g_cfgSendMs = 1000 / sendHz;
    g_cfgApplyMs = 1000 / applyHz;
    int maxDist = (int)GetPrivateProfileIntA("Sync", "MaxDistance", 4000, g_iniPath);
    g_cfgMaxDistance = (float)(maxDist < 100 ? 100 : maxDist);
    g_cfgRestrainAvatar = GetPrivateProfileIntA("Sync", "RestrainAvatar", 1, g_iniPath) != 0;

    // [Avatar] Auto=1 Male=000245A6 Female=00023188
    if (GetPrivateProfileIntA("Avatar", "Auto", -1, g_iniPath) == -1) {
        WritePrivateProfileStringA("Avatar", "Auto", "1", g_iniPath);
        WritePrivateProfileStringA("Avatar", "Male", "000245A6", g_iniPath);
        WritePrivateProfileStringA("Avatar", "Female", "00023188", g_iniPath);
    }
    g_cfgAutoAvatar = GetPrivateProfileIntA("Avatar", "Auto", 1, g_iniPath) != 0;
    char baseHex[16] = {};
    GetPrivateProfileStringA("Avatar", "Male", "000245A6", baseHex, sizeof(baseHex), g_iniPath);
    g_cfgAvatarMale = strtoul(baseHex, nullptr, 16);
    GetPrivateProfileStringA("Avatar", "Female", "00023188", baseHex, sizeof(baseHex), g_iniPath);
    g_cfgAvatarFemale = strtoul(baseHex, nullptr, 16);
    // v0.25 [Icons] Talk / Trade = base form (hex) placed above the avatar, Scale (x100) = size
    GetPrivateProfileStringA("Icons", "Talk", "0006E625", baseHex, sizeof(baseHex), g_iniPath);
    g_cfgIconTalk = strtoul(baseHex, nullptr, 16);
    GetPrivateProfileStringA("Icons", "Trade", "0004152B", baseHex, sizeof(baseHex), g_iniPath);
    g_cfgIconTrade = strtoul(baseHex, nullptr, 16);
    int iconScale = (int)GetPrivateProfileIntA("Icons", "Scale", -1, g_iniPath);
    if (iconScale < 10 || iconScale > 300) { iconScale = 50; WritePrivateProfileStringA("Icons", "Scale", "50", g_iniPath); }
    g_cfgIconScale = iconScale / 100.0f;
    // v0.38 [Icons] Player = static placed above every avatar all the time (hex, 0 = none), PlayerScale (percent)
    GetPrivateProfileStringA("Icons", "Player", "00012D15", baseHex, sizeof(baseHex), g_iniPath);
    g_cfgIconPlayer = strtoul(baseHex, nullptr, 16);
    if (GetPrivateProfileIntA("Icons", "Player", -1, g_iniPath) == -1) WritePrivateProfileStringA("Icons", "Player", "00012D15", g_iniPath);
    int playerScale = (int)GetPrivateProfileIntA("Icons", "PlayerScale", -1, g_iniPath);
    if (playerScale < 5 || playerScale > 1000) { playerScale = 50; WritePrivateProfileStringA("Icons", "PlayerScale", "50", g_iniPath); }
    g_cfgIconPlayerScale = playerScale / 100.0f;
    LogF("[CONFIG] icons: player marker %08X (scale %d%%)", g_cfgIconPlayer, playerScale);
    int tradeScale = (int)GetPrivateProfileIntA("Icons", "TradeScale", -1, g_iniPath);
    if (tradeScale < 5 || tradeScale > 300) { tradeScale = 20; WritePrivateProfileStringA("Icons", "TradeScale", "20", g_iniPath); }
    g_cfgIconTradeScale = tradeScale / 100.0f;
    if (GetPrivateProfileIntA("Icons", "Talk", -1, g_iniPath) == -1) WritePrivateProfileStringA("Icons", "Talk", "0006E625", g_iniPath);
    if (GetPrivateProfileIntA("Icons", "Trade", -1, g_iniPath) == -1) WritePrivateProfileStringA("Icons", "Trade", "0004152B", g_iniPath);
    g_cfgHorseMode = (int)GetPrivateProfileIntA("Avatar", "Horse", -1, g_iniPath);
    if (g_cfgHorseMode < 0 || g_cfgHorseMode > 2) { g_cfgHorseMode = 1; WritePrivateProfileStringA("Avatar", "Horse", "1", g_iniPath); }
    LogF("[CONFIG] avatar auto=%d male=%08X female=%08X horse=%d", g_cfgAutoAvatar ? 1 : 0, g_cfgAvatarMale, g_cfgAvatarFemale, g_cfgHorseMode);

    // [Quests] Sync=1, Exclude=0001E7D6,00022B8E (form IDs never synchronised)
    g_cfgQuestSync = GetPrivateProfileIntA("Quests", "Sync", 1, g_iniPath) != 0;
    char exclude[1024] = {};
    GetPrivateProfileStringA("Quests", "Exclude", "", exclude, sizeof(exclude), g_iniPath);
    g_cfgQuestExcludeCount = 0;
    for (char* p = exclude; *p && g_cfgQuestExcludeCount < 64; ) {
        char* end = nullptr;
        unsigned long v = strtoul(p, &end, 16);
        if (end == p) { ++p; continue; }
        g_cfgQuestExclude[g_cfgQuestExcludeCount++] = (UInt32)v;
        p = end;
    }
    // [NPC] Role=off|host|client  Hz=10  Max=40  Range=4000
    char role[16] = {};
    GetPrivateProfileStringA("NPC", "Role", "", role, sizeof(role), g_iniPath);
    if (!role[0]) {
        WritePrivateProfileStringA("NPC", "Role", "off", g_iniPath);
        WritePrivateProfileStringA("NPC", "Hz", "10", g_iniPath);
        WritePrivateProfileStringA("NPC", "Max", "64", g_iniPath);
        WritePrivateProfileStringA("NPC", "Range", "4000", g_iniPath);
    }
    g_cfgNpcRole = _stricmp(role, "host") == 0 ? kNpc_Host : (_stricmp(role, "client") == 0 ? kNpc_Client : kNpc_Off);
    int npcHz = (int)GetPrivateProfileIntA("NPC", "Hz", 10, g_iniPath);
    npcHz = npcHz < 1 ? 1 : (npcHz > 15 ? 15 : npcHz);
    g_cfgNpcSendMs = 1000 / npcHz;
    int npcMax = (int)GetPrivateProfileIntA("NPC", "Max", 64, g_iniPath);
    g_cfgNpcMax = npcMax < 1 ? 1 : (npcMax > kMaxNpcs ? kMaxNpcs : npcMax);
    int npcRange = (int)GetPrivateProfileIntA("NPC", "Range", 4000, g_iniPath);
    g_cfgNpcRange = (float)(npcRange < 500 ? 500 : npcRange);
    LogF("[CONFIG] npc role=%s hz=%d max=%d range=%.0f",
        g_cfgNpcRole == kNpc_Host ? "host" : (g_cfgNpcRole == kNpc_Client ? "client" : "off"),
        npcHz, g_cfgNpcMax, (double)g_cfgNpcRange);

    if (GetPrivateProfileIntA("Quests", "Sync", -1, g_iniPath) == -1) {
        WritePrivateProfileStringA("Quests", "Sync", "1", g_iniPath);
        WritePrivateProfileStringA("Quests", "Exclude", "", g_iniPath);
    }
    // v0.35: scripted scenes (prison cell, tutorial, Strange Door) are each player's own.
    int scenes = (int)GetPrivateProfileIntA("Quests", "ExcludeScenes", -1, g_iniPath);
    if (scenes == -1) { scenes = 1; WritePrivateProfileStringA("Quests", "ExcludeScenes", "1", g_iniPath); }
    g_cfgExcludeScenes = scenes != 0;
    LogF("[CONFIG] quests: scripted scenes %s (Charactergen, MQ01, SE01Door)", g_cfgExcludeScenes ? "not shared" : "shared");
    // v0.36 [Dialogue] Share=1: what an NPC says to a player is said again, on the other PCs, to that player's avatar.
    int share = (int)GetPrivateProfileIntA("Dialogue", "Share", -1, g_iniPath);
    if (share == -1) { share = 1; WritePrivateProfileStringA("Dialogue", "Share", "1", g_iniPath); }
    g_cfgShareSpeech = share != 0;
    LogF("[CONFIG] dialogue: NPC lines %s with the other players", g_cfgShareSpeech ? "shared" : "not shared");
    // v0.45: the other players' NPC lines are drawn as subtitles and their voice file is played here.
    int subs = (int)GetPrivateProfileIntA("Dialogue", "Subtitles", -1, g_iniPath);
    if (subs < 0 || subs > 2) { subs = 1; WritePrivateProfileStringA("Dialogue", "Subtitles", "1", g_iniPath); }
    g_cfgSubtitles = subs;
    int voice = (int)GetPrivateProfileIntA("Dialogue", "Voice", -1, g_iniPath);
    if (voice == -1) { voice = 1; WritePrivateProfileStringA("Dialogue", "Voice", "1", g_iniPath); }
    g_cfgVoice = voice != 0;
    int subY = (int)GetPrivateProfileIntA("Dialogue", "SubtitleY", -1, g_iniPath);
    if (subY < 5 || subY > 95) { subY = 66; WritePrivateProfileStringA("Dialogue", "SubtitleY", "66", g_iniPath); }
    g_cfgSubtitleY = subY;
    LogF("[CONFIG] dialogue: subtitles of the other players' NPC lines %s, voice %s, subtitle at %d%% of the screen height",
         g_cfgSubtitles == 2 ? "always" : (g_cfgSubtitles == 1 ? "on" : "off"), g_cfgVoice ? "on" : "off", g_cfgSubtitleY);
    // v0.37 [Game] SyncDifficulty=1: the host's difficulty slider is applied on every client.
    int syncDiff = (int)GetPrivateProfileIntA("Game", "SyncDifficulty", -1, g_iniPath);
    if (syncDiff == -1) { syncDiff = 1; WritePrivateProfileStringA("Game", "SyncDifficulty", "1", g_iniPath); }
    g_cfgSyncDifficulty = syncDiff != 0;
    // v0.40 [Marker] HUD=1: a badge drawn on the screen above every other player (Data\Menus\OblivionLAN\marker.xml),
    // Name=1: with the player's name. HUD=0 falls back on the 3D marker ([Icons] Player).
    int hud = (int)GetPrivateProfileIntA("Marker", "HUD", -1, g_iniPath);
    if (hud == -1) { hud = 1; WritePrivateProfileStringA("Marker", "HUD", "1", g_iniPath); }
    int hudName = (int)GetPrivateProfileIntA("Marker", "Name", -1, g_iniPath);
    if (hudName == -1) { hudName = 1; WritePrivateProfileStringA("Marker", "Name", "1", g_iniPath); }
    g_cfgHudMarker = hud != 0;
    g_cfgHudMarkerName = hudName != 0;
    LogF("[CONFIG] marker: HUD badge %s%s", g_cfgHudMarker ? "on" : "off", g_cfgHudMarker && g_cfgHudMarkerName ? " with the player's name" : "");
    LogF("[CONFIG] difficulty: %s", g_cfgSyncDifficulty ? "the host's slider applies to everyone" : "each player keeps their own");
    // v0.20 options, written with their defaults the first time.
    static const struct { const char* section; const char* key; bool* value; } kFlags[] = {
        {"Log", "Verbose", &g_cfgVerbose}, {"World", "Sync", &g_cfgWorldSync},
        {"Objects", "Sync", &g_cfgObjectSync}, {"Quests", "CatchUp", &g_cfgQuestCatchUp},
        {"Network", "Udp", &g_cfgUdp}, {"Sync", "DirectMove", &g_cfgDirectMove},
        {"Game", "RealTimeMenus", &g_cfgRealTimeMenus}, {"Game", "AllowSecondInstance", &g_cfgSecondInstance},
        {"Sync", "SmoothWeapon", &g_cfgSmoothWeapon},
        {"PvP", "Damage", &g_cfgPvpDamage}, {"PvP", "Crime", &g_cfgPvpCrime},
        {"Coop", "Revive", &g_cfgRevive}, {"Coop", "WaitAgree", &g_cfgWaitAgree},
        {"Coop", "SneakPastPlayers", &g_cfgSneakPastPlayers},
        {"Mods", "Warn", &g_cfgModsWarn},
    };
    for (auto& f : kFlags) {
        int v = (int)GetPrivateProfileIntA(f.section, f.key, -1, g_iniPath);
        if (v == -1) WritePrivateProfileStringA(f.section, f.key, *f.value ? "1" : "0", g_iniPath);
        else *f.value = v != 0;
    }
    g_cfgReviveTime = (int)GetPrivateProfileIntA("Coop", "ReviveTime", -1, g_iniPath);
    if (g_cfgReviveTime < 10 || g_cfgReviveTime > 600) {
        g_cfgReviveTime = 45;
        WritePrivateProfileStringA("Coop", "ReviveTime", "45", g_iniPath);
    }
    LogF("[CONFIG] co-op: revive %s (%d s to be helped), waiting and sleeping %s", g_cfgRevive ? "on" : "off (Revive=0)",
         g_cfgReviveTime, g_cfgWaitAgree ? "need the other players' agreement" : "free (WaitAgree=0)");
    LogF("[CONFIG] sneaking: %s", g_cfgSneakPastPlayers ? "the other players' avatars never detect you"
                                                         : "the other players' avatars detect you like NPCs (SneakPastPlayers=0)");
    LogF("[CONFIG] players: %s, hitting another player is %s", g_cfgPvpDamage ? "can hurt each other" : "cannot hurt each other ([PvP] Damage=0)",
         g_cfgPvpCrime ? "a crime as for any NPC" : "not a crime ([PvP] Crime=0)");
    LogF("[CONFIG] mods: %s", g_cfgModsWarn ? "a player with other mods or another load order is named on screen"
                                            : "lists not compared ([Mods] Warn=0)");
    LogF("[CONFIG] weapons: draw and sheathe %s", g_cfgSmoothWeapon ? "without a 3D rebuild" : "with a 3D rebuild (SmoothWeapon=0)");
    LogF("[CONFIG] verbose=%d world=%d objects=%d quest_catchup=%d udp=%d direct_move=%d realtime_menus=%d", g_cfgVerbose,
         g_cfgWorldSync, g_cfgObjectSync, g_cfgQuestCatchUp, g_cfgUdp, g_cfgDirectMove, g_cfgRealTimeMenus);

    LogF("[CONFIG] %s server=%s:%d name=%s auto_connect=%d send=%ums apply=%ums max_distance=%.0f restrain=%d quests=%d excluded=%d",
        g_iniPath, g_cfgServer, g_cfgPort, g_cfgName, g_cfgAutoConnect ? 1 : 0,
        (unsigned)g_cfgSendMs, (unsigned)g_cfgApplyMs, (double)g_cfgMaxDistance, g_cfgRestrainAvatar ? 1 : 0,
        g_cfgQuestSync ? 1 : 0, g_cfgQuestExcludeCount);
}

// ---------------------------------------------------------------- tiny parsing helpers
// Not a general JSON parser: the relay emits a known, compact format.
static bool ExtractNumber(const char* text, const char* key, double& value) {
    char token[32];
    sprintf_s(token, "\"%s\":", key);
    const char* start = strstr(text, token);
    if (!start) return false;
    start += strlen(token);
    char* end = nullptr;
    value = strtod(start, &end);
    return end != start && std::isfinite(value) && fabs(value) < 100000000.0;
}

// "key":N for a raw 32-bit value (ExtractNumber refuses values above 1e8).
static bool ExtractUInt32(const char* text, const char* key, UInt32& value) {
    char token[32];
    sprintf_s(token, "\"%s\":", key);
    const char* start = strstr(text, token);
    if (!start) return false;
    start += strlen(token);
    char* end = nullptr;
    unsigned long long v = _strtoui64(start, &end, 10);
    if (end == start || v > 0xFFFFFFFFull) return false;
    value = (UInt32)v;
    return true;
}

// "key":[n1,n2,...] with exactly count numbers.
static bool ExtractNumberArray(const char* text, const char* key, float* out, int count) {
    char token[32];
    sprintf_s(token, "\"%s\":[", key);
    const char* p = strstr(text, token);
    if (!p) return false;
    p += strlen(token);
    for (int i = 0; i < count; ++i) {
        char* end = nullptr;
        double d = strtod(p, &end);
        if (end == p || !std::isfinite(d) || fabs(d) > 1e6) return false;
        out[i] = (float)d;
        p = end;
        if (*p != (i + 1 < count ? ',' : ']')) return false;
        ++p;
    }
    return true;
}

static bool ExtractString(const char* text, const char* key, char* out, size_t outSize) {
    char token[32];
    sprintf_s(token, "\"%s\":\"", key);
    const char* start = strstr(text, token);
    if (!start) return false;
    start += strlen(token);
    size_t n = 0;
    while (start[n] && start[n] != '"' && n < outSize - 1) { out[n] = start[n]; ++n; }
    out[n] = 0;
    return start[n] == '"';
}

// v0.45: free text travels as hex of its bytes (no JSON escaping, any code page).
static void HexEncode(const char* in, char* out, size_t outSize) {
    static const char kDigits[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *in && n + 2 < outSize; ++in) {
        unsigned char c = (unsigned char)*in;
        out[n++] = kDigits[c >> 4];
        out[n++] = kDigits[c & 15];
    }
    out[n] = 0;
}
static int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
static bool HexDecode(const char* hex, char* out, size_t outSize) {
    size_t n = 0;
    for (; hex[0] && hex[1] && n + 1 < outSize; hex += 2) {
        int hi = HexDigit(hex[0]), lo = HexDigit(hex[1]);
        if (hi < 0 || lo < 0) { out[0] = 0; return false; }
        unsigned char c = (unsigned char)(hi * 16 + lo);
        out[n++] = c < 0x20 ? ' ' : (char)c;
    }
    out[n] = 0;
    return true;
}

// Caller holds g_lock.
static PeerState* FindPeer(UInt32 id, bool create) {
    PeerState* freeSlot = nullptr;
    for (auto& p : g_peers) {
        if (p.active && p.id == id) return &p;
        if (!p.active && !freeSlot) freeSlot = &p;
    }
    if (!create || !freeSlot) return nullptr;
    *freeSlot = {};
    freeSlot->id = id;
    freeSlot->active = true;
    return freeSlot;
}

static void HandleLine(const char* line) {
    bool isState = strstr(line, "\"type\":\"state\"") != nullptr;
    double id = 0;
    if (isState) {
        double x, y, z, yaw = 0;
        char cell[16] = "unknown";
        if (!ExtractNumber(line, "id", id) || !ExtractNumber(line, "x", x) ||
            !ExtractNumber(line, "y", y) || !ExtractNumber(line, "z", z)) return;
        ExtractNumber(line, "yaw", yaw);
        ExtractString(line, "cell", cell, sizeof(cell));
        char anim[16] = "idle";
        ExtractString(line, "anim", anim, sizeof(anim));
        char act[24] = "";
        ExtractString(line, "act", act, sizeof(act));
        double actSeq = 0, flags = 0;
        ExtractNumber(line, "aseq", actSeq);
        ExtractNumber(line, "flags", flags);
        float stats[6];
        bool hasStats = ExtractNumberArray(line, "stats", stats, 6);
        char horseHex[16] = {};
        UInt32 horse = 0, horseRef = 0;
        if (ExtractString(line, "horse", horseHex, sizeof(horseHex)) && strlen(horseHex) == 8)
            horse = (UInt32)strtoul(horseHex, nullptr, 16);
        if (ExtractString(line, "hr", horseHex, sizeof(horseHex)) && strlen(horseHex) == 8)
            horseRef = (UInt32)strtoul(horseHex, nullptr, 16);
        UInt32 furniture = 0;
        double furMarker = 0x7F, sitState = 0;
        if (ExtractString(line, "fur", horseHex, sizeof(horseHex)) && strlen(horseHex) == 8) {
            furniture = (UInt32)strtoul(horseHex, nullptr, 16);
            ExtractNumber(line, "fm", furMarker);
            ExtractNumber(line, "ss", sitState);
        }
        if (id < 1 || floor(id) != id) return;
        UInt32 seq = 0;
        ExtractUInt32(line, "seq", seq);
        double pitch = 0, arrows = 0;
        ExtractNumber(line, "pitch", pitch);
        ExtractNumber(line, "arw", arrows);
        unsigned count;
        EnterCriticalSection(&g_lock);
        PeerState* p = FindPeer((UInt32)id, true);
        // The same state can come by UDP and TCP, and UDP may reorder: keep only newer ones.
        if (p && seq && p->lastSeq && seq <= p->lastSeq && p->lastSeq - seq < 100000) p = nullptr;
        if (p) {
            if (seq) p->lastSeq = seq;
            p->pitch = (float)pitch;
            p->arrowSeq = (int)arrows;
            DWORD now = GetTickCount();
            // Keep the previous sample unless the peer changed cell or was silent (no lerp across a jump).
            bool continuous = p->hasState && strcmp(p->cell, cell) == 0 && (DWORD)(now - p->tick) < 500;
            p->prevX = continuous ? p->x : (float)x;
            p->prevY = continuous ? p->y : (float)y;
            p->prevZ = continuous ? p->z : (float)z;
            p->prevYaw = continuous ? p->yaw : (float)yaw;
            p->prevTick = continuous ? p->tick : now;
            p->hasState = true;
            p->x = (float)x; p->y = (float)y; p->z = (float)z; p->yaw = (float)yaw;
            strcpy_s(p->cell, cell);
            strcpy_s(p->anim, anim);
            strcpy_s(p->act, act);
            p->actSeq = (int)actSeq;
            p->flags = (int)flags & 0xFF;
            if (hasStats) memcpy(p->stats, stats, sizeof(stats));
            p->hasStats = hasStats;
            if (horse && !p->horse) LogF("[HORSE] state: player %u is now on horse base %08X (ref %08X)", p->id, horse, horseRef);
            p->horse = horse;
            p->horseRef = horseRef;
            if (furniture && !p->furniture) LogV("[SIT] player %u sits on %08X (marker %d, state %d)", p->id, furniture, (int)furMarker, (int)sitState);
            p->furniture = furniture;
            p->furMarker = (int)furMarker;
            p->sitState = (int)sitState;
            double mnu = 0;
            ExtractNumber(line, "mnu", mnu);
            p->menu = (int)mnu;
            p->tick = now;
        }
        count = ++g_receivedStates;
        strcpy_s(g_lastPeerState, line);
        LeaveCriticalSection(&g_lock);
        // States arrive ~10/s: log the first one and then 1 in 100.
        if (count == 1 || count % 100 == 0) LogF("[NET RX] (state #%u) %s", count, line);
        return;
    }
    bool isClaim = strstr(line, "\"type\":\"npcclaim\"") != nullptr;
    if (isClaim || strstr(line, "\"type\":\"npcs\"")) {
        // {"type":"npcs","id":N,"cell":"W0000003C","list":[["0001C352",31394,68350,3583,180],...]}
        // npcclaim (v0.20): same list, NPCs a client drives itself (arrest, dialogue, fight with it).
        if (!isClaim && g_cfgNpcRole != kNpc_Client) {
            if (g_cfgNpcRole == kNpc_Host) InterlockedExchange(&g_twoHosts, 1);
            static bool s_warned = false;
            if (!s_warned) {
                s_warned = true;
                WriteLog("[NPC] WARNING: the other PC shares its NPCs but this PC has [NPC] Role="
                         "off/host in OblivionLAN.ini. Set Role=client to see the same NPCs.");
            }
            return;
        }
        if (isClaim && g_cfgNpcRole != kNpc_Host) return;
        char cell[16] = {};
        if (!ExtractString(line, "cell", cell, sizeof(cell))) return;
        const char* q = strstr(line, "\"list\":[");
        if (!q) return;
        q += strlen("\"list\":[");
        NpcEntry entries[kMaxNpcs];
        int count = 0;
        while (count < kMaxNpcs && (q = strstr(q, "[\"")) != nullptr) {
            char* end = nullptr;
            unsigned long ref = strtoul(q + 2, &end, 16);
            if (end != q + 10 || *end != '"') break;
            float v[6] = {0, 0, 0, 0, -1, 0};
            const char* p = end + 1;
            bool ok = true;
            int n = 0;
            for (; n < 6 && ok && *p == ',' && p[1] != '"'; ++n) {   // x, y, z, yaw [, hp [, state]]
                char* numEnd = nullptr;
                double d = strtod(p + 1, &numEnd);
                if (numEnd == p + 1 || !std::isfinite(d) || fabs(d) > 1e8) ok = false;
                v[n] = (float)d;
                p = numEnd;
            }
            UInt32 base = 0;
            if (ok && *p == ',' && p[1] == '"') { // v0.20: [, "base"]
                char* baseEnd = nullptr;
                base = (UInt32)strtoul(p + 2, &baseEnd, 16);
                if (baseEnd != p + 10 || *baseEnd != '"') ok = false;
                else p = baseEnd + 1;
            }
            if (!ok || n < 4 || *p != ']') break;
            entries[count++] = {(UInt32)ref, v[0], v[1], v[2], v[3], v[4], (int)v[5], base};
            q = p + 1;
        }
        double hostId = 0;
        ExtractNumber(line, "id", hostId);
        NpcSnapshot& S = isClaim ? g_claimSnap : g_hostSnap;
        EnterCriticalSection(&g_lock);
        memcpy(S.entries, entries, count * sizeof(NpcEntry));
        S.count = count;
        S.peer = (UInt32)hostId;
        strcpy_s(S.cell, cell);
        ++S.seq;
        S.tick = GetTickCount();
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"hit\"") || strstr(line, "\"type\":\"npcdmg\"")) {
        // {"type":"hit","id":N,"to":M,"dmg":12.5}: our avatar on the other PC was hurt.
        // {"type":"npcdmg","id":N,"ref":"0001C352","dmg":12.5}: an NPC we drive was hurt there.
        double dmg = 0, to = 0;
        if (!ExtractNumber(line, "dmg", dmg) || dmg <= 0 || dmg > 100000) return;
        ExtractNumber(line, "id", id);
        UInt32 target = 0;
        if (strstr(line, "\"type\":\"hit\"")) {
            if (!ExtractNumber(line, "to", to) || (UInt32)to != g_myId) return;
            target = 0x14;
        } else {
            if (g_cfgNpcRole == kNpc_Off) return;
            char refHex[16] = {};
            if (!ExtractString(line, "ref", refHex, sizeof(refHex))) return;
            char* end = nullptr;
            target = (UInt32)strtoul(refHex, &end, 16);
            if (end != refHex + 8 || !target) return;
        }
        EnterCriticalSection(&g_lock);
        if (g_damageQueueCount < 64) g_damageQueue[g_damageQueueCount++] = {target, (float)dmg, (UInt32)id};
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"look\"")) {
        // {"type":"look","id":N,"race":"...","hair":"...","eyes":"...","hlen":U,"hcol":U,"skel":"...",
        //  "fggs":[50],"fgga":[30],"fgts":[50]}
        PlayerLook look = {};
        char hex[3][16] = {};
        UInt32 hlen = 0, hcol = 0;
        if (!ExtractNumber(line, "id", id) || id < 1 ||
            !ExtractString(line, "race", hex[0], 16) || !ExtractString(line, "hair", hex[1], 16) ||
            !ExtractString(line, "eyes", hex[2], 16) || !ExtractUInt32(line, "hlen", hlen) ||
            !ExtractUInt32(line, "hcol", hcol) || !ExtractString(line, "skel", look.skeleton, sizeof(look.skeleton)) ||
            !ExtractNumberArray(line, "fggs", look.face[0], 50) || !ExtractNumberArray(line, "fgga", look.face[1], 30) ||
            !ExtractNumberArray(line, "fgts", look.face[2], 50)) {
            WriteLog("[LOOK] appearance message not understood (ignored)");
            return;
        }
        look.race = (UInt32)strtoul(hex[0], nullptr, 16);
        look.hair = (UInt32)strtoul(hex[1], nullptr, 16);
        look.eyes = (UInt32)strtoul(hex[2], nullptr, 16);
        look.hairLength = hlen;
        look.hairColor = hcol;
        EnterCriticalSection(&g_lock);
        PlayerLook& slot = g_peerLooks[(UInt32)id];
        look.version = slot.version + 1;
        slot = look;
        LeaveCriticalSection(&g_lock);
        LogF("[LOOK] appearance of player %u received (race %08X, hair %08X, eyes %08X)", (UInt32)id,
             look.race, look.hair, look.eyes);
        return;
    }
    if (strstr(line, "\"type\":\"cast\"")) {
        // {"type":"cast","id":N,"caster":"P","spell":"00012345","target":"0001C352"}
        CastEvent c = {};
        char spellHex[16] = {};
        if (!ExtractString(line, "caster", c.caster, sizeof(c.caster)) ||
            !ExtractString(line, "target", c.target, sizeof(c.target)) ||
            !ExtractString(line, "spell", spellHex, sizeof(spellHex))) return;
        char* end = nullptr;
        c.spell = (UInt32)strtoul(spellHex, &end, 16);
        if (end != spellHex + 8 || !c.spell) return;
        if (ExtractNumber(line, "id", id) && id >= 1) c.peer = (UInt32)id;
        EnterCriticalSection(&g_lock);
        if (g_castQueueCount < 32) g_castQueue[g_castQueueCount++] = c;
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"uok\"")) {
        if (!InterlockedExchange(&g_udpOk, 1)) WriteLog("[NET] UDP works: positions now go by UDP (faster)");
        return;
    }
    if (strstr(line, "\"type\":\"world\"")) {
        // {"type":"world","id":N,"h":13.5,"dp":12,"d":5,"m":7,"y":433,"ts":30,"w":"00038EEE","cell":"W..","auth":1}
        WorldState w = {};
        double d = 0, m = 0, y = 0, auth = 0;
        char weatherHex[16] = {};
        if (!ExtractNumber(line, "id", id) || !ExtractNumber(line, "h", w.hour) || !ExtractNumber(line, "dp", w.daysPassed) ||
            !ExtractNumber(line, "d", d) || !ExtractNumber(line, "m", m) || !ExtractNumber(line, "y", y) ||
            !ExtractNumber(line, "ts", w.timeScale)) return;
        if (w.hour < 0 || w.hour >= 24.5 || w.daysPassed < 0 || w.timeScale < 0 || w.timeScale > 10000) return;
        ExtractNumber(line, "auth", auth);
        ExtractString(line, "cell", w.cell, sizeof(w.cell));
        if (ExtractString(line, "w", weatherHex, sizeof(weatherHex)) && strlen(weatherHex) == 8)
            w.weather = (UInt32)strtoul(weatherHex, nullptr, 16);
        w.day = (int)d; w.month = (int)m; w.year = (int)y; w.authority = auth != 0; w.peer = (UInt32)id;
        EnterCriticalSection(&g_lock);
        w.version = g_rxWorld.version + 1;
        g_rxWorld = w;
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"obj\"") || strstr(line, "\"type\":\"take\"") || strstr(line, "\"type\":\"drop\"")) {
        char refHex[16] = {};
        if (!ExtractString(line, "ref", refHex, sizeof(refHex))) return;
        char* end = nullptr;
        UInt32 ref = (UInt32)strtoul(refHex, &end, 16);
        if (end != refHex + 8 || !ref || !ExtractNumber(line, "id", id) || id < 1) return;
        EnterCriticalSection(&g_lock);
        if (strstr(line, "\"type\":\"obj\"")) {
            // {"type":"obj","id":N,"ref":"0001C352","open":1,"lock":0}  open/lock -1 = unknown
            double open = -1, lock = -1, fire = 0;
            ExtractNumber(line, "open", open);
            ExtractNumber(line, "lock", lock);
            ExtractNumber(line, "fire", fire);
            if (g_objQueue.size() < 64) g_objQueue.push_back({ref, (int)open, (int)lock, (int)fire});
        } else if (strstr(line, "\"type\":\"take\"")) {
            // {"type":"take","id":N,"ref":"...","owner":M}: owner = player who dropped it (0 = from the game data)
            UInt32 owner = 0;
            ExtractUInt32(line, "owner", owner);
            if (g_takeQueue.size() < 64) g_takeQueue.push_back({(UInt32)id, ref, owner});
        } else {
            // {"type":"drop","id":N,"item":"...","ref":"...","n":1,"x":..,"y":..,"z":..}
            char itemHex[16] = {};
            double n = 1, x = 0, y = 0, z = 0;
            if (ExtractString(line, "item", itemHex, sizeof(itemHex)) && strlen(itemHex) == 8 &&
                ExtractNumber(line, "n", n) && ExtractNumber(line, "x", x) && ExtractNumber(line, "y", y) &&
                ExtractNumber(line, "z", z) && n >= 1 && n <= 100000 && g_dropQueue.size() < 64)
                g_dropQueue.push_back({(UInt32)id, (UInt32)strtoul(itemHex, nullptr, 16), ref, (int)n,
                                       (float)x, (float)y, (float)z});
        }
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"cont\"")) {
        // {"type":"cont","id":N,"ref":"...","items":[["0000000F",120],...]}
        ContEvent c;
        char refHex[16] = {};
        if (!ExtractString(line, "ref", refHex, sizeof(refHex)) || strlen(refHex) != 8) return;
        c.ref = (UInt32)strtoul(refHex, nullptr, 16);
        const char* q = strstr(line, "\"items\":[");
        if (!q || !c.ref) return;
        q += strlen("\"items\":[");
        while ((q = strstr(q, "[\"")) != nullptr && c.items.size() < 200) {
            char* end = nullptr;
            UInt32 item = (UInt32)strtoul(q + 2, &end, 16);
            if (end != q + 10 || end[0] != '"' || end[1] != ',') return;
            long n = strtol(end + 2, &end, 10);
            if (*end != ']' || n < 0 || n > 1000000) return;
            c.items.push_back({item, (int)n});
            q = end + 1;
        }
        EnterCriticalSection(&g_lock);
        if (g_contQueue.size() < 16) g_contQueue.push_back(c);
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"made\"")) {
        // {"type":"made","id":N,"id":"FF00ABCD","kind":"potion","name":"<hex>","base":"...","ench":"...",...,"fx":[[code,mag,area,dur,range,av],...]}
        MadeForm m = {};
        char idHex[16] = {}, baseHex[16] = {}, enchHex[16] = {}, oidHex[16] = {}, nameHex[136] = {};
        double peer = 0, orig = 0, v[8] = {};
        const char* idKey = strstr(line, "\"fid\":\""); // v0.24: the form ID is "fid" ("id" is the player)
        if (!ExtractNumber(line, "id", peer) || peer < 1 || !idKey || !ExtractString(idKey, "fid", idHex, sizeof(idHex)) ||
            strlen(idHex) != 8 || !ExtractString(line, "kind", m.kind, sizeof(m.kind)) ||
            !ExtractString(line, "name", nameHex, sizeof(nameHex)) || !ExtractString(line, "base", baseHex, sizeof(baseHex)) ||
            !ExtractString(line, "ench", enchHex, sizeof(enchHex))) return;
        m.peer = (UInt32)peer;
        m.id = (UInt32)strtoul(idHex, nullptr, 16);
        m.base = (UInt32)strtoul(baseHex, nullptr, 16);
        m.enchId = (UInt32)strtoul(enchHex, nullptr, 16);
        if (ExtractNumber(line, "orig", orig) && ExtractString(line, "oid", oidHex, sizeof(oidHex)) && strlen(oidHex) == 8) {
            m.orig = (UInt32)orig;
            m.origId = (UInt32)strtoul(oidHex, nullptr, 16);
        }
        size_t n = strlen(nameHex) / 2;
        for (size_t i = 0; i < n && i < sizeof(m.name) - 1; ++i) {
            unsigned b = 0;
            if (sscanf_s(nameHex + 2 * i, "%2X", &b) != 1) break;
            m.name[i] = (char)b;
        }
        ExtractString(line, "model", m.model, sizeof(m.model));
        ExtractString(line, "icon", m.icon, sizeof(m.icon));
        static const char* const kNum[] = {"etype", "charge", "cost", "stype", "level", "sflags", "value", "weight"};
        for (int i = 0; i < 8; ++i) ExtractNumber(line, kNum[i], v[i]);
        m.etype = (UInt32)v[0]; m.charge = (UInt32)v[1]; m.cost = (UInt32)v[2]; m.stype = (UInt32)v[3];
        m.level = (UInt32)v[4]; m.sflags = (UInt32)v[5]; m.value = (UInt32)v[6]; m.weight = (float)v[7];
        const char* q = strstr(line, "\"fx\":[");
        if (!q) return;
        q += 6;
        while (*q == '[' && m.fxCount < 8) {
            UInt32* dst = &m.fx[m.fxCount].code;
            for (int i = 0; i < 6; ++i) {
                char* end = nullptr;
                unsigned long u = strtoul(q + 1, &end, 10);
                if (end == q + 1) return;
                dst[i] = (UInt32)u;
                q = end;
                if (*q != (i < 5 ? ',' : ']')) return;
            }
            ++m.fxCount;
            ++q;
            if (*q == ',') ++q;
        }
        EnterCriticalSection(&g_lock);
        if (g_madeQueue.size() < 32) g_madeQueue.push_back(m);
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"sheet\"")) {
        // {"type":"sheet","id":N,"lvl":5,"av":[29 values],"gold":120,"bounty":0,"scale":1.0}
        double lvl = 0, gold = 0, bounty = 0, scale = 1;
        float av[29];
        if (!ExtractNumber(line, "id", id) || id < 1 || !ExtractNumber(line, "lvl", lvl) ||
            !ExtractNumberArray(line, "av", av, 29)) return;
        ExtractNumber(line, "gold", gold);
        ExtractNumber(line, "bounty", bounty);
        ExtractNumber(line, "scale", scale);
        if (scale < 0.1 || scale > 10) scale = 1;
        EnterCriticalSection(&g_lock);
        PeerState* p = FindPeer((UInt32)id, true);
        if (p) {
            p->level = (int)lvl;
            memcpy(p->av, av, sizeof(av));
            p->gold = (int)gold; p->bounty = (int)bounty; p->scale = (float)scale;
            p->hasSheet = true;
            ++p->sheetVersion;
        }
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"sig\"")) {
        // v0.48 {"type":"sig","id":N,"k":"revive"|"waitask"|"waitok","to":M}
        char k[16] = {};
        double from = 0, to = 0;
        if (!ExtractString(line, "k", k, sizeof(k)) || !ExtractNumber(line, "id", from) || from < 1) return;
        ExtractNumber(line, "to", to);
        if (strcmp(k, "revive") == 0) { if ((UInt32)to == g_myId) InterlockedExchange(&g_reviveBy, (LONG)from); }
        else if (strcmp(k, "waitask") == 0) InterlockedExchange(&g_waitAskFrom, (LONG)from);
        else if (strcmp(k, "waitok") == 0) { if ((UInt32)to == g_myId) InterlockedExchange(&g_waitOkFrom, (LONG)from); }
        return;
    }
    if (strstr(line, "\"type\":\"mods\"")) {
        // v0.52 {"type":"mods","id":N,"list":[crc,...]}: player N's mods, in load order
        double from = 0;
        const char* q = strstr(line, "\"list\":[");
        if (!ExtractNumber(line, "id", from) || from < 1 || !q) return;
        q += 8;
        std::vector<UInt32> list;
        while (*q && *q != ']' && list.size() < 255) {
            char* end = nullptr;
            unsigned long v = strtoul(q, &end, 10);
            if (end == q) break;
            list.push_back((UInt32)v);
            q = end;
            while (*q == ',' || *q == ' ') ++q;
        }
        EnterCriticalSection(&g_lock);
        g_peerMods[(UInt32)from] = list;
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"diff\"")) {
        // v0.37 {"type":"diff","id":N,"v":0.25}: the host's difficulty slider (-1..1)
        double v = 0;
        if (!ExtractNumber(line, "v", v) || !std::isfinite(v) || v < -1.0 || v > 1.0) return;
        EnterCriticalSection(&g_lock);
        g_diffValue = (float)v;
        LeaveCriticalSection(&g_lock);
        InterlockedExchange(&g_diffPending, 1);
        return;
    }
    if (strstr(line, "\"type\":\"say\"")) {
        // v0.45 {"type":"say","id":N,"ref":"0001C352","name":hex,"text":hex,"voice":hex,"emo":n,"emov":n,"conv":0|1}:
        // the NPC ref (00000000 = an actor the others do not have) said this line to player N.
        char refHex[16] = {}, nameHex[100] = {}, textHex[820] = {}, voiceHex[404] = {};
        double peer = 0, emo = 0, emov = 0, conv = 0;
        if (!ExtractNumber(line, "id", peer) || peer < 1 || !ExtractString(line, "ref", refHex, sizeof(refHex))) return;
        char* end = nullptr;
        unsigned long ref = strtoul(refHex, &end, 16);
        if (end != refHex + 8) return;
        if (!ExtractString(line, "name", nameHex, sizeof(nameHex))) nameHex[0] = 0;
        if (!ExtractString(line, "text", textHex, sizeof(textHex))) textHex[0] = 0;
        if (!ExtractString(line, "voice", voiceHex, sizeof(voiceHex))) voiceHex[0] = 0;
        ExtractNumber(line, "emo", emo); ExtractNumber(line, "emov", emov); ExtractNumber(line, "conv", conv);
        static SayEvent e; // reader thread only
        memset(&e, 0, sizeof(e));
        e.peer = (UInt32)peer; e.speaker = (UInt32)ref;
        e.emo = emo >= 0 && emo <= 6 ? (UInt32)emo : 0;
        e.emov = emov >= 0 && emov <= 100 ? (UInt32)emov : 0;
        e.conv = conv != 0;
        HexDecode(nameHex, e.name, sizeof(e.name));
        HexDecode(textHex, e.text, sizeof(e.text));
        HexDecode(voiceHex, e.voice, sizeof(e.voice));
        if (!e.text[0] && !e.voice[0]) return;
        EnterCriticalSection(&g_lock);
        if (g_sayQueueCount < 16) g_sayQueue[g_sayQueueCount++] = e;
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"npcdead\"")) {
        // {"type":"npcdead","id":N,"ref":"0001C352"}
        char refHex[16] = {};
        if (!ExtractString(line, "ref", refHex, sizeof(refHex))) return;
        char* end = nullptr;
        unsigned long ref = strtoul(refHex, &end, 16);
        if (end != refHex + 8) return;
        LogF("[NET RX] NPC %08lX died on the other PC", ref);
        EnterCriticalSection(&g_lock);
        if (g_npcDeadQueueCount < 64) g_npcDeadQueue[g_npcDeadQueueCount++] = (UInt32)ref;
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"quest\"")) {
        // {"type":"quest","id":N,"quest":"0001E7D6","stage":10}
        char questHex[16] = {};
        double stage = -1;
        if (!ExtractNumber(line, "id", id) || id < 1 || !ExtractString(line, "quest", questHex, sizeof(questHex)) ||
            !ExtractNumber(line, "stage", stage) || stage < 0 || stage > 255) return;
        char* end = nullptr;
        unsigned long quest = strtoul(questHex, &end, 16);
        if (end != questHex + 8) return;
        LogV("[NET RX] quest %08lX stage %d from peer %u", quest, (int)stage, (UInt32)id);
        EnterCriticalSection(&g_lock);
        if (g_questQueueCount < 512)
            g_questQueue[g_questQueueCount++] = {(UInt32)quest, (UInt8)stage, (UInt32)id};
        LeaveCriticalSection(&g_lock);
        return;
    }
    if (strstr(line, "\"type\":\"equip\"")) {
        // {"type":"equip","id":N,"items":["0001C3A5",...]}
        UInt32 items[32];
        int count = 0;
        if (!ExtractNumber(line, "id", id) || id < 1) return;
        const char* q = strstr(line, "\"items\":[");
        if (!q) return;
        q += strlen("\"items\":[");
        while (*q && *q != ']' && count < 32) {
            if (*q == '"') {
                char* end = nullptr;
                unsigned long v = strtoul(q + 1, &end, 16);
                if (end == q + 9 && *end == '"') items[count++] = (UInt32)v;
                q = end && *end ? end + 1 : q + 1;
            } else {
                ++q;
            }
        }
        bool changed = false;
        EnterCriticalSection(&g_lock);
        PeerState* p = FindPeer((UInt32)id, true);
        if (p) {
            changed = !p->hasEquip || p->equipCount != count ||
                memcmp(p->equip, items, count * sizeof(UInt32)) != 0;
            if (changed) {
                memcpy(p->equip, items, count * sizeof(UInt32));
                p->equipCount = count;
                p->hasEquip = true;
                ++p->equipVersion;
            }
        }
        LeaveCriticalSection(&g_lock);
        if (changed) LogF("[NET RX] equipment of peer %u changed: %d items", (UInt32)id, count);
        return;
    }
    LogF("[NET RX] %s", line);
    EnterCriticalSection(&g_lock);
    if (strstr(line, "\"type\":\"welcome\"")) {
        for (auto& p : g_peers) p = {};
        // The first "id" in a welcome is ours; the players list follows it.
        if (ExtractNumber(line, "id", id) && id >= 1) g_myId = (UInt32)id;
        {
            // v0.48: an older server drops the revive and wait signals: both features stay off with it.
            char sv[16] = {};
            LONG sigs = ExtractString(line, "server", sv, sizeof(sv)) && atof(sv) >= 0.475 ? 1 : 0;
            InterlockedExchange(&g_serverSigs, sigs);
            if (!sigs) WriteLog("[NET] the relay server is older than 0.48: revive and wait agreement are off until the host restarts it with the new server.py");
            InterlockedExchange(&g_serverMods, sv[0] && atof(sv) >= 0.515 ? 1 : 0); // v0.52
        }
        g_peerMods.clear();
        InterlockedExchange(&g_modsDirty, 1);
        const char* players = strstr(line, "\"players\":[");
        if (players) {
            // Register already-connected players (their state arrives with the next update).
            const char* q = players;
            while ((q = strstr(q + 1, "{\"id\":")) != nullptr) {
                double pid = 0;
                if (ExtractNumber(q, "id", pid) && pid >= 1) {
                    PeerState* p = FindPeer((UInt32)pid, true);
                    if (p) ExtractString(q, "ver", p->ver, sizeof(p->ver)), ExtractString(q, "name", p->name, sizeof(p->name)), InterlockedExchange(&g_catchUpPending, 1);
                }
            }
        }
        UInt32 token = 0;
        if (ExtractUInt32(line, "token", token)) InterlockedExchange(&g_udpToken, (LONG)token);
        InterlockedExchange(&g_madeResetPending, 1);
        InterlockedExchange(&g_udpOk, 0);
        InterlockedExchange(&g_lookDirty, 1);
    } else if (strstr(line, "\"type\":\"join\"")) {
        if (ExtractNumber(line, "id", id) && id >= 1) {
            PeerState* p = FindPeer((UInt32)id, true);
            if (p) ExtractString(line, "ver", p->ver, sizeof(p->ver)), ExtractString(line, "name", p->name, sizeof(p->name));
        }
        InterlockedExchange(&g_lookDirty, 1); // the newcomer needs our appearance
        InterlockedExchange(&g_catchUpPending, 1); // and our quest progress
        InterlockedExchange(&g_madeResetPending, 1); // and the recipes of our made items
        InterlockedExchange(&g_modsDirty, 1); // and our mod list (v0.52)
    } else if (strstr(line, "\"type\":\"leave\"")) {
        if (ExtractNumber(line, "id", id)) {
            PeerState* p = FindPeer((UInt32)id, false);
            if (p) *p = {};
        }
    }
    LeaveCriticalSection(&g_lock);
}

// ---------------------------------------------------------------- network
static DWORD WINAPI ReadMessages(LPVOID parameter) {
    SOCKET sock = (SOCKET)(uintptr_t)parameter;
    char buffer[8192]; // NPC snapshots can reach ~2 KB per line
    size_t used = 0;
    while (!InterlockedCompareExchange(&g_stop, 0, 0)) {
        char chunk[1024];
        int n = recv(sock, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            if (chunk[i] == '\n') {
                buffer[used] = '\0';
                HandleLine(buffer);
                used = 0;
            } else if (used < sizeof(buffer) - 1) {
                buffer[used++] = chunk[i];
            } else {
                used = 0; // discard overlong line
            }
        }
    }
    InterlockedExchange(&g_readerAlive, 0);
    WriteLog("[NET] Reader stopped (server disconnected or local shutdown)");
    return 0;
}

static bool SendLine(const char* line) {
    if (g_socket == INVALID_SOCKET) return false;
    size_t remaining = strlen(line);
    const char* ptr = line;
    while (remaining) {
        int count = send(g_socket, ptr, static_cast<int>(remaining), 0);
        if (count <= 0) return false;
        ptr += count;
        remaining -= count;
    }
    return true;
}

// ---- v0.20 UDP: positions go by UDP once the server answered over UDP (lower delay, no
// waiting behind a lost packet). Everything else, and a 1/s copy of the position, stays on TCP.
static SOCKET g_udp = INVALID_SOCKET;
static HANDLE g_udpReader = nullptr;
static DWORD g_udpHelloTick = 0;
static int g_udpHelloCount = 0;

static DWORD WINAPI ReadUdp(LPVOID parameter) {
    SOCKET s = (SOCKET)(uintptr_t)parameter;
    char buf[8200];
    while (!InterlockedCompareExchange(&g_stop, 0, 0)) {
        int n = recv(s, buf, sizeof(buf) - 1, 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAECONNRESET) continue; // ICMP "port unreachable": keep listening
            break;
        }
        if (n <= 0) continue;
        buf[n] = 0;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        if (n > 0) HandleLine(buf);
    }
    return 0;
}

static bool SendUdp(const char* line) {
    if (g_udp == INVALID_SOCKET) return false;
    int len = (int)strlen(line);
    return send(g_udp, line, len, 0) == len;
}

// Called by the game thread once per send interval: asks the server for UDP until it answers.
static void UdpHandshake(DWORD now) {
    LONG token = InterlockedCompareExchange(&g_udpToken, 0, 0);
    if (!g_cfgUdp || g_udp == INVALID_SOCKET || !token) return;
    if (InterlockedCompareExchange(&g_udpOk, 0, 0) == 1) {
        InterlockedExchange(&g_udpOk, 2);
        SendLine("{\"type\":\"udpready\"}\n"); // the server may now send us positions by UDP
        return;
    }
    if (InterlockedCompareExchange(&g_udpOk, 0, 0) || g_udpHelloCount >= 10 || (DWORD)(now - g_udpHelloTick) < 1000) return;
    g_udpHelloTick = now;
    if (++g_udpHelloCount == 10) WriteLog("[NET] no UDP answer from the server (firewall?): positions stay on TCP");
    char hello[64];
    sprintf_s(hello, "{\"type\":\"uhello\",\"tok\":%lu}\n", (unsigned long)(UInt32)token);
    SendUdp(hello);
}

static void OpenUdp(const sockaddr* addr, int addrLen) {
    g_udpHelloCount = 0;
    g_udpHelloTick = 0;
    InterlockedExchange(&g_udpOk, 0);
    InterlockedExchange(&g_udpToken, 0);
    if (!g_cfgUdp) return;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;
    if (connect(s, addr, addrLen) != 0) { closesocket(s); return; }
    g_udp = s;
    g_udpReader = CreateThread(nullptr, 0, ReadUdp, reinterpret_cast<LPVOID>((uintptr_t)s), 0, nullptr);
    if (!g_udpReader) { closesocket(s); g_udp = INVALID_SOCKET; }
}

static void Disconnect() {
    InterlockedExchange(&g_stop, 1);
    if (g_udp != INVALID_SOCKET) {
        closesocket(g_udp); // unblocks recv in the UDP thread
        g_udp = INVALID_SOCKET;
    }
    if (g_udpReader) {
        WaitForSingleObject(g_udpReader, 1500);
        CloseHandle(g_udpReader);
        g_udpReader = nullptr;
    }
    InterlockedExchange(&g_udpOk, 0);
    InterlockedExchange(&g_udpToken, 0);
    if (g_socket != INVALID_SOCKET) {
        shutdown(g_socket, SD_BOTH);
        closesocket(g_socket);
        g_socket = INVALID_SOCKET;
    }
    if (g_reader) {
        WaitForSingleObject(g_reader, 1500);
        CloseHandle(g_reader);
        g_reader = nullptr;
    }
    if (g_wsa) { WSACleanup(); g_wsa = false; }
    if (g_lockReady) {
        EnterCriticalSection(&g_lock);
        for (auto& p : g_peers) p = {};
        g_myId = 0;
        LeaveCriticalSection(&g_lock);
    }
}

// Non-blocking connect with a 2 s timeout, so a missing LAN server never freezes the game.
static bool ConnectToServer() {
    Disconnect();
    EnterCriticalSection(&g_lock);
    g_receivedStates = 0; g_lastPeerState[0] = 0;
    LeaveCriticalSection(&g_lock);
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    g_wsa = true;

    addrinfo hints = {}, *found = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    char port[8];
    sprintf_s(port, "%d", g_cfgPort);
    if (getaddrinfo(g_cfgServer, port, &hints, &found) != 0 || !found) {
        LogF("[NET ERROR] Cannot resolve server '%s'", g_cfgServer);
        Disconnect(); return false;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { freeaddrinfo(found); Disconnect(); return false; }
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    int rc = connect(s, found->ai_addr, (int)found->ai_addrlen);
    sockaddr_storage serverAddr = {};
    int serverAddrLen = (int)found->ai_addrlen;
    memcpy(&serverAddr, found->ai_addr, found->ai_addrlen);
    freeaddrinfo(found);
    bool ok = rc == 0;
    if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set writable, failed;
        FD_ZERO(&writable); FD_SET(s, &writable);
        FD_ZERO(&failed); FD_SET(s, &failed);
        timeval timeout = {2, 0};
        if (select(0, nullptr, &writable, &failed, &timeout) == 1 && FD_ISSET(s, &writable)) ok = true;
    }
    if (!ok) { closesocket(s); Disconnect(); return false; }
    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));

    // v0.55: the server runs on this PC when both ends of the connection have the same address
    // (127.0.0.1, the LAN address or the VPN address of this PC).
    {
        sockaddr_in here = {}, there = {};
        int a = sizeof(here), b = sizeof(there);
        g_serverIsLocal = getsockname(s, (sockaddr*)&here, &a) != 0 || getpeername(s, (sockaddr*)&there, &b) != 0 ||
                          here.sin_addr.s_addr == there.sin_addr.s_addr;
    }
    g_socket = s;
    InterlockedExchange(&g_stop, 0);
    InterlockedExchange(&g_readerAlive, 1); // set before the thread starts; it clears it on exit
    g_reader = CreateThread(nullptr, 0, ReadMessages, reinterpret_cast<LPVOID>((uintptr_t)s), 0, nullptr);
    if (!g_reader) { InterlockedExchange(&g_readerAlive, 0); Disconnect(); return false; }
    OpenUdp(reinterpret_cast<sockaddr*>(&serverAddr), serverAddrLen);
    char hello[128];
    sprintf_s(hello, "{\"type\":\"hello\",\"name\":\"%s\",\"ver\":\"" OLAN_VERSION_STR "\"}\n", g_cfgName);
    if (!SendLine(hello)) { Disconnect(); return false; }
    return true;
}

static bool ConnectAndLog() {
    bool ok = ConnectToServer();
    g_lastSentEquipCount = -1; // announce our equipment right away
    g_questBaselineReady = false; // re-record quest stages: no catch-up of old progress
    if (ok) LogF("[NET] Connected to %s:%d as %s", g_cfgServer, g_cfgPort, g_cfgName);
    else LogF("[NET ERROR] Could not connect to %s:%d (server started? firewall? IP in OblivionLAN.ini?)",
        g_cfgServer, g_cfgPort);
    return ok;
}

// ---------------------------------------------------------------- v0.56 what the plugin costs (game thread only)
// Time spent in each step of OnTick, written once a minute ([PERF]): without it, nothing told whether
// a slow game was slow because of the plugin, nor which part of it.
struct PerfSlot { const char* name; double total, worst; };
static PerfSlot g_perf[48];
static int g_perfCount = 0, g_perfCur = -1;
static LONGLONG g_perfStart = 0, g_perfTickStart = 0, g_perfPrevTick = 0, g_perfPeriod = 0;
static double g_perfTickTotal = 0, g_perfTickWorst = 0, g_perfFrameTotal = 0, g_perfFrameWorst = 0, g_perfCmdTotal = 0;
static const char* g_perfWorstStep = "";
static unsigned g_perfTicks = 0, g_perfFrames = 0, g_perfCmds = 0;
static LONGLONG PerfNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double PerfMs(LONGLONG ticks) {
    static double s_ms = 0;
    if (s_ms == 0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_ms = 1000.0 / (double)f.QuadPart; }
    return (double)ticks * s_ms;
}
static double g_perfStepWorst = 0;            // slowest step of this tick
static const char* g_perfStepWorstName = "";
static void PerfClose(LONGLONG t) {
    if (g_perfCur < 0) return;
    double ms = PerfMs(t - g_perfStart);
    PerfSlot& s = g_perf[g_perfCur];
    s.total += ms;
    if (ms > s.worst) s.worst = ms;
    if (ms > g_perfStepWorst) { g_perfStepWorst = ms; g_perfStepWorstName = s.name; }
    g_perfCur = -1;
}
// Starts a step of OnTick: named for the crash report as before, and timed. The name is a literal.
static void Step(const char* name) {
    g_step = name;
    LONGLONG t = PerfNow();
    PerfClose(t);
    int i = 0;
    while (i < g_perfCount && g_perf[i].name != name) ++i;
    if (i == g_perfCount) {
        if (g_perfCount == 48) return;
        g_perf[g_perfCount++] = {name, 0, 0};
    }
    g_perfCur = i;
    g_perfStart = t;
}
static void PerfBegin() {
    LONGLONG t = PerfNow();
    if (g_perfPrevTick) {
        double ms = PerfMs(t - g_perfPrevTick);
        if (ms < 1000.0) { // longer: a loading screen, not a frame
            ++g_perfFrames;
            g_perfFrameTotal += ms;
            if (ms > g_perfFrameWorst) g_perfFrameWorst = ms;
        }
    }
    g_perfPrevTick = g_perfTickStart = t;
    if (!g_perfPeriod) g_perfPeriod = t;
    g_perfStepWorst = 0;
    g_perfStepWorstName = "";
}
static void PerfEnd() {
    LONGLONG t = PerfNow();
    PerfClose(t);
    double ms = PerfMs(t - g_perfTickStart);
    ++g_perfTicks;
    g_perfTickTotal += ms;
    if (ms > g_perfTickWorst) { g_perfTickWorst = ms; g_perfWorstStep = g_perfStepWorstName; }
    double seconds = PerfMs(t - g_perfPeriod) / 1000.0;
    if (seconds < 60.0) return;
    if (g_inGame && g_socket != INVALID_SOCKET && g_perfFrames > 0) {
        double perFrame = g_perfTickTotal / g_perfTicks, frame = g_perfFrameTotal / g_perfFrames;
        LogF("[PERF] %.0f s, %u frames: %.1f ms per frame (%.0f fps, worst %.0f ms); the plugin takes %.3f ms of it (%.1f%%), "
             "worst %.1f ms (%s)", seconds, g_perfFrames, frame, 1000.0 / frame, g_perfFrameWorst, perFrame,
             100.0 * perFrame / frame, g_perfTickWorst, g_perfWorstStep);
        std::sort(g_perf, g_perf + g_perfCount, [](const PerfSlot& a, const PerfSlot& b) { return a.total > b.total; });
        char line[420] = "[PERF] most:";
        for (int i = 0; i < g_perfCount && i < 5; ++i) {
            char part[80];
            _snprintf_s(part, _TRUNCATE, " %s %.3f (worst %.1f);", g_perf[i].name, g_perf[i].total / g_perfTicks, g_perf[i].worst);
            strcat_s(line, part);
        }
        LogF("%s console commands %u, %.3f ms each", line, g_perfCmds, g_perfCmds ? g_perfCmdTotal / g_perfCmds : 0.0);
    }
    g_perfCount = 0;
    g_perfTicks = g_perfFrames = g_perfCmds = 0;
    g_perfTickTotal = g_perfTickWorst = g_perfFrameTotal = g_perfFrameWorst = g_perfCmdTotal = 0;
    g_perfWorstStep = "";
    g_perfPeriod = t;
}

// ---------------------------------------------------------------- game helpers (game thread only)
static TESObjectREFR* GetPlayerRef() {
    PlayerCharacter* player = *kThePlayerAddr;
    return reinterpret_cast<TESObjectREFR*>(player);
}

// "I<cell formID>" for interiors, "W<worldspace formID>" for exteriors.
static void GetCellKeyRaw(TESObjectREFR* ref, char out[16]) {
    TESObjectCELL* cell = ref->parentCell;
    if (!cell || cell->typeID != kFormType_Cell) return;
    if (cell->flags0 & TESObjectCELL::kFlags0_Interior) {
        sprintf_s(out, 16, "I%08X", cell->refID);
    } else if (cell->worldSpace) {
        sprintf_s(out, 16, "W%08X", static_cast<TESForm*>(cell->worldSpace)->refID);
    }
}
static void GetCellKey(TESObjectREFR* ref, char out[16]) {
    strcpy_s(out, 16, "unknown");
    if (!ref) return;
    __try { GetCellKeyRaw(ref, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { strcpy_s(out, 16, "unknown"); }
}

// v0.10 used "0001C352.SetPos X ..." with no calling ref: it never moved the NPC.
// Commands now run with the NPC as the calling reference ("SetPos X ..." on that ref).
// Note: RunScriptLine2 returns false even when the command works (tested in game,
// v0.10.1), so its result is not used to decide anything.
static bool RunOnRef(TESObjectREFR* ref, const char* line) {
    if (!g_console || !g_console->RunScriptLine2 || !ref) return false;
    LONGLONG start = PerfNow(); // v0.56
    bool ok = g_console->RunScriptLine2(line, ref, true);
    g_perfCmdTotal += PerfMs(PerfNow() - start);
    ++g_perfCmds;
    return ok;
}

// ---- v0.20 direct move: what the console SetPos / SetAngle commands do inside the engine
// (Oblivion.exe 1.2.416, handlers 0x508FC0 and 0x509110), without parsing four console lines
// per actor and per frame:
//  TESObjectREFR::SetPos(x, y, z) 0x4D8A30, SetAngleZ(radians) 0x4D8A10,
//  actors: character controller 0x65A2C0 -> bhkCharacterController::SetPosition 0x452A10
//  (skipped in state 4), then the 3D node: translation at +0x54, collision sync 0x897A20,
//  NiAVObject::Update(0, 0) 0x707370.
typedef void (__cdecl* _SyncCollision)(NiNode*, bool);
static const _SyncCollision kSyncCollision = (_SyncCollision)0x00897A20;

static bool FastMoveRaw(TESObjectREFR* ref, float x, float y, float z, float yawDeg) {
    ThisStdCall(0x004D8A30, ref, x, y, z);
    ThisStdCall(0x004D8A10, ref, (float)(yawDeg * 0.017453292519943295));
    if (ref->IsActor() && *(void**)((char*)ref + 0x58)) {
        UInt8* ctrl = (UInt8*)ThisStdCall(0x0065A2C0, ref);
        float p[3] = {x, y, z};
        if (ctrl && *(UInt32*)(ctrl + 0x1EC) != 4) ThisStdCall(0x00452A10, ctrl, p);
    }
    NiNode* node = ref->GetNiNode();
    if (node) {
        float* t = (float*)((UInt8*)node + 0x54);
        t[0] = x; t[1] = y; t[2] = z;
        float rot[9];
        ThisStdCall(0x004D7AF0, ref, rot);            // rotation matrix from rotX/Y/Z
        memcpy((UInt8*)node + 0x30, rot, sizeof(rot));
        kSyncCollision(node, true);
        ThisStdCall(0x00707370, node, 0.0f, 0);
    }
    return true;
}

// Places an actor (or any reference) and turns it. Falls back on the console commands
// for good if the engine call ever fails.
static void MoveRef(TESObjectREFR* ref, float x, float y, float z, float yawDeg) {
    if (!ref) return;
    if (g_cfgDirectMove) {
        bool ok;
        __try { ok = FastMoveRaw(ref, x, y, z, yawDeg); }
        __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        if (ok) return;
        g_cfgDirectMove = false;
        LogF("[MOVE] direct engine move failed on %08X: back to console SetPos", ref->refID);
    }
    char cmd[64];
    sprintf_s(cmd, "SetPos X %.2f", (double)x); RunOnRef(ref, cmd);
    sprintf_s(cmd, "SetPos Y %.2f", (double)y); RunOnRef(ref, cmd);
    sprintf_s(cmd, "SetPos Z %.2f", (double)z); RunOnRef(ref, cmd);
    sprintf_s(cmd, "SetAngle Z %.1f", (double)yawDeg); RunOnRef(ref, cmd);
}

// Vanilla condition functions (GetOpenState, GetLocked, GetLevel...) called through their eval handler.
static OBSECommandTableInterface* g_cmdTable = nullptr;
static double EvalCondition(const char* name, TESObjectREFR* ref, double fallback) {
    if (!g_cmdTable || !g_cmdTable->GetByName || !ref) return fallback;
    // v0.56: xOBSE compares the name with every command of its table until it matches (0.7 us for GetDead,
    // 4 us for IsInCombat), for every NPC nearby. Looked up once: commands are only added while the game
    // starts, before the first call here. The names are literals, so comparing the pointers is enough.
    static struct { const char* name; const CommandInfo* info; } s_known[64];
    static int s_knownCount = 0;
    const CommandInfo* c = nullptr;
    for (int i = 0; i < s_knownCount && !c; ++i) if (s_known[i].name == name) c = s_known[i].info;
    if (!c) {
        c = g_cmdTable->GetByName(name);
        if (c && s_knownCount < 64) s_known[s_knownCount++] = {name, c};
    }
    if (!c || !c->eval) return fallback;
    double r = fallback;
    __try { c->eval(ref, nullptr, nullptr, &r); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return fallback; }
    return r;
}

// Looks the avatar up again on every use so a stale pointer is never kept.
static TESObjectREFR* ResolveAvatar() {
    if (!g_boundActorRef) return nullptr;
    TESForm* form = kLookupFormByID(g_boundActorRef);
    if (!form || (form->typeID != kFormType_ACHR && form->typeID != kFormType_ACRE)) return nullptr;
    if (form->flags & TESForm::kFormFlags_Deleted) return nullptr;
    return static_cast<TESObjectREFR*>(form);
}

static void EnsureAnnounced(UInt32 formId);
static UInt32 MapRemoteForm(UInt32 peer, UInt32 id);
// ---------------------------------------------------------------- equipment (game thread only)
// Inventory walk over the SDK layouts. tList keeps its head node private, so it is
// read through this mirror: a tList* points at its embedded head {item, next}.
struct RawNode { void* item; RawNode* next; };

static const int kMaxEquip = 32;

static bool IsSyncedItemType(UInt8 typeID) {
    return typeID == kFormType_Armor || typeID == kFormType_Clothing || typeID == kFormType_Weapon ||
           typeID == kFormType_Ammo || typeID == kFormType_Light;
}

static ExtraContainerChanges* GetContainerChanges(TESObjectREFR* ref) {
    for (BSExtraData* x = ref->baseExtraList.m_data; x; x = x->next)
        if (x->type == kExtraData_ContainerChanges) return static_cast<ExtraContainerChanges*>(x);
    return nullptr;
}

static bool ListIsWorn(ExtraDataList* list) {
    for (BSExtraData* x = list->m_data; x; x = x->next)
        if (x->type == kExtraData_Worn || x->type == kExtraData_WornLeft) return true;
    return false;
}

// Equipped synced items of an actor. Returns -1 if memory could not be read.
static int CollectWornRaw(TESObjectREFR* ref, UInt32* out, int max) {
    int count = 0;
    ExtraContainerChanges* xc = GetContainerChanges(ref);
    if (!xc || !xc->data || !xc->data->objList) return 0;
    for (RawNode* n = reinterpret_cast<RawNode*>(xc->data->objList); n; n = n->next) {
        auto* entry = static_cast<ExtraContainerChanges::EntryData*>(n->item);
        if (!entry || !entry->type || !entry->extendData || !IsSyncedItemType(entry->type->typeID)) continue;
        for (RawNode* x = reinterpret_cast<RawNode*>(entry->extendData); x; x = x->next) {
            auto* list = static_cast<ExtraDataList*>(x->item);
            if (list && ListIsWorn(list)) {
                if (count < max) out[count++] = entry->type->refID;
                break;
            }
        }
    }
    return count;
}
static int CollectWorn(TESObjectREFR* ref, UInt32* out, int max) {
    if (!ref) return -1;
    __try { return CollectWornRaw(ref, out, max); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Count added on top of the base container (enough to know if we gave it the item).
static int AddedCountRaw(TESObjectREFR* ref, UInt32 formID) {
    ExtraContainerChanges* xc = GetContainerChanges(ref);
    if (!xc || !xc->data || !xc->data->objList) return 0;
    for (RawNode* n = reinterpret_cast<RawNode*>(xc->data->objList); n; n = n->next) {
        auto* entry = static_cast<ExtraContainerChanges::EntryData*>(n->item);
        if (entry && entry->type && entry->type->refID == formID) return entry->countDelta;
    }
    return 0;
}
static int AddedCount(TESObjectREFR* ref, UInt32 formID) {
    __try { return AddedCountRaw(ref, formID); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static bool Contains(const UInt32* list, int count, UInt32 v) {
    for (int i = 0; i < count; ++i) if (list[i] == v) return true;
    return false;
}

static UInt32 g_lastSentEquip[kMaxEquip] = {};
static DWORD g_lastEquipCheckTick = 0;
static DWORD g_lastEquipSendTick = 0;
static bool g_loggedCreatedItems = false;

// Sends the local player's equipment when it changes, and every 5 s for late joiners.
static bool SendEquipmentIfNeeded(DWORD now) {
    if ((DWORD)(now - g_lastEquipCheckTick) < 1000) return true;
    g_lastEquipCheckTick = now;
    UInt32 worn[kMaxEquip];
    int count = CollectWorn(GetPlayerRef(), worn, kMaxEquip);
    if (count < 0) { WriteLog("[EQUIP] Could not read player inventory"); return true; }
    // Items created in game (enchanted, custom) have FF-prefixed IDs that do not exist on the other PC.
    int kept = 0;
    for (int i = 0; i < count; ++i) {
        if ((worn[i] >> 24) == 0xFF) EnsureAnnounced(worn[i]); // v0.20: enchanted by the player
        worn[kept++] = worn[i];
    }
    bool changed = kept != g_lastSentEquipCount || memcmp(worn, g_lastSentEquip, kept * sizeof(UInt32)) != 0;
    if (!changed && (DWORD)(now - g_lastEquipSendTick) < 5000) return true;
    char payload[600];
    int len = sprintf_s(payload, "{\"type\":\"equip\",\"items\":[");
    for (int i = 0; i < kept; ++i)
        len += sprintf_s(payload + len, sizeof(payload) - len, "%s\"%08X\"", i ? "," : "", worn[i]);
    sprintf_s(payload + len, sizeof(payload) - len, "]}\n");
    if (!SendLine(payload)) return false;
    if (changed) LogF("[EQUIP] Sent %d equipped items", kept);
    memcpy(g_lastSentEquip, worn, kept * sizeof(UInt32));
    g_lastSentEquipCount = kept;
    g_lastEquipSendTick = now;
    return true;
}

// How items are given to the avatar: console "AddItem" first (no risk); if that has
// no effect, the engine's TESObjectREFR::AddItem virtual (declared in the SDK).
enum AddMode { kAdd_Console, kAdd_Engine };
static AddMode g_addMode = kAdd_Console;
static UInt32 g_pendingConsoleAdd = 0;   // item given by console last pass, to verify
static bool g_consoleAddVerified = false;
static unsigned g_appliedEquipVersion = 0;
static UInt32 g_appliedEquipPeer = 0;
static DWORD g_lastEquipSyncTick = 0;
// v0.55: a whole outfit is changed one piece at a time, every 200 ms. The host crashed three times
// (0x47C8F1) in the same second as "3 equipped, 5 removed" in one frame: the other player's clothes
// swapped for the prison's. A lead, not a proof: the same swap did not crash twice.
static bool g_equipMore = false;       // pieces left to change on this avatar
static int g_equipPasses = 0;
static bool g_equipStageNew = false;   // the change under way comes from a new list
static bool g_equipStageChanged = false;

static void GiveItem(TESObjectREFR* avatar, TESForm* form) {
    if (g_addMode == kAdd_Console) {
        // Arrows: a whole quiver, the avatar shoots real arrows (v0.20).
        int count = form->typeID == kFormType_Ammo ? 50 : 1;
        char cmd[48];
        sprintf_s(cmd, "AddItem %08X %d", form->refID, count);
        RunOnRef(avatar, cmd);
        if (!g_consoleAddVerified) g_pendingConsoleAdd = form->refID;
    } else {
        avatar->AddItem(form, nullptr, form->typeID == kFormType_Ammo ? 50 : 1);
    }
}

static int EquippedByProcessRaw(TESObjectREFR* a, UInt32* out) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return 0;
    UInt32* vt = *(UInt32**)proc;
    int n = 0;
    for (int k = 0; k < 2; ++k) {
        auto* e = (ExtraContainerChanges::EntryData*)ThisStdCall(vt[(k ? 0xF4 : 0xEC) / 4], proc, (UInt32)1);
        if (e && e->type) out[n++] = e->type->refID;
    }
    return n;
}
static int EquippedByProcess(TESObjectREFR* a, UInt32* out) {
    __try { return EquippedByProcessRaw(a, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// v0.46 equip lock. Oblivion.exe 1.2.416: EquipItem's last argument adds extra data 0x47 to the worn
// item's extra list; the engine's own unequips (weapon choice at a draw, AI) then leave the item alone.
// 0x0041F370 (thiscall, ExtraDataList*, bool) sets or clears it. The avatar's bow and arrows were
// taken off by the engine at the draw, leaving bare fists.
static ExtraDataList* FindWornListRaw(TESObjectREFR* ref, UInt32 formID) {
    ExtraContainerChanges* xc = GetContainerChanges(ref);
    if (!xc || !xc->data || !xc->data->objList) return nullptr;
    for (RawNode* n = reinterpret_cast<RawNode*>(xc->data->objList); n; n = n->next) {
        auto* entry = static_cast<ExtraContainerChanges::EntryData*>(n->item);
        if (!entry || !entry->type || entry->type->refID != formID || !entry->extendData) continue;
        for (RawNode* x = reinterpret_cast<RawNode*>(entry->extendData); x; x = x->next) {
            auto* list = static_cast<ExtraDataList*>(x->item);
            if (list && ListIsWorn(list)) return list;
        }
    }
    return nullptr;
}
static bool ListIsLocked(ExtraDataList* list) {
    for (BSExtraData* x = list->m_data; x; x = x->next)
        if (x->type == 0x47) return true;
    return false;
}
// -1 = not worn, 0 = worn, 1 = worn and locked. With unlock, the lock is removed (1 = it was there).
static int WornLockRaw(TESObjectREFR* ref, UInt32 formID, bool unlock) {
    ExtraDataList* list = FindWornListRaw(ref, formID);
    if (!list) return -1;
    if (!ListIsLocked(list)) return 0;
    if (unlock) ThisStdCall(0x0041F370, list, (UInt32)0);
    return 1;
}
static int WornLock(TESObjectREFR* ref, UInt32 formID, bool unlock) {
    if (!ref) return -1;
    __try { return WornLockRaw(ref, formID, unlock); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
// Verbose: what the actor wears as weapon and ammunition, and what its process holds.
static void LogEquipState(TESObjectREFR* a, const char* when) {
    if (!g_cfgVerbose || !a) return;
    UInt32 worn[kMaxEquip];
    int n = CollectWorn(a, worn, kMaxEquip);
    UInt32 hands[2] = {0, 0};
    EquippedByProcess(a, hands);
    char buf[200];
    int len = 0;
    buf[0] = 0;
    for (int i = 0; i < n && len < 170; ++i) {
        TESForm* f = kLookupFormByID(worn[i]);
        if (!f || (f->typeID != kFormType_Weapon && f->typeID != kFormType_Ammo)) continue;
        len += sprintf_s(buf + len, sizeof(buf) - len, " %08X%s", worn[i], WornLock(a, worn[i], false) == 1 ? "(locked)" : "");
    }
    LogV("[EQUIP] %08X %s: weapon state %d, worn weapon and ammo:%s, held by the process: %08X %08X", a->refID, when,
         AvatarWeaponOut(a, -1), len ? buf : " none", hands[0], hands[1]);
}

// Returns true when an item was equipped or removed (the weapon must then be drawn again).
static bool g_equipListApplied = false; // v0.28: set by SyncAvatarEquipment when a new list changed something
// v0.46: set by SyncAvatarEquipment when it put a drawn weapon away to change it: 1 = take the new one
// in hand again without animation, 2 = with a 3D rebuild (the weapon could not be moved back).
static int g_equipRedraw = 0;
static bool SyncAvatarEquipment(TESObjectREFR* avatar, const PeerState& peer, DWORD now) {
    if (!peer.hasEquip) return false;
    bool newList = peer.id != g_appliedEquipPeer || peer.equipVersion != g_appliedEquipVersion;
    // Re-check every 2 s even without news, in case the NPC changed clothes by itself.
    if (!newList && (DWORD)(now - g_lastEquipSyncTick) < (g_equipMore ? 200u : 2000u)) return false;
    g_lastEquipSyncTick = now;

    // Verify the console AddItem of the previous pass once; fall back if it did nothing.
    if (g_pendingConsoleAdd && g_addMode == kAdd_Console) {
        if (AddedCount(avatar, g_pendingConsoleAdd) <= 0) {
            g_addMode = kAdd_Engine;
            LogF("[EQUIP] Console AddItem %08X had no effect; switching to engine AddItem", g_pendingConsoleAdd);
        } else {
            g_consoleAddVerified = true;
            LogF("[EQUIP] Console AddItem works (%08X received)", g_pendingConsoleAdd);
        }
        g_pendingConsoleAdd = 0;
    }

    static std::map<UInt64, int> s_attempts;   // (avatar, item) -> EquipItem calls that changed nothing
    if (newList) s_attempts.clear();
    UInt32 worn[kMaxEquip + 2];
    int wornCount = CollectWorn(avatar, worn, kMaxEquip);
    if (wornCount < 0) { WriteLog("[EQUIP] Could not read avatar inventory"); return false; }
    UInt32 inHands[2];
    int inHandsCount = EquippedByProcess(avatar, inHands);
    for (int i = 0; i < inHandsCount; ++i)
        if (!Contains(worn, wornCount, inHands[i])) worn[wornCount++] = inHands[i];
    Actor* actor = reinterpret_cast<Actor*>(avatar);
    int removed = 0, equipped = 0, missing = 0;
    // v0.20: items made by that player are known here under our own IDs (0 = not remade yet).
    UInt32 wanted[kMaxEquip];
    for (int i = 0; i < peer.equipCount; ++i) wanted[i] = MapRemoteForm(peer.id, peer.equip[i]);
    // v0.55: more than two clothes or armor pieces to change, some of them taken off: one per pass.
    // Weapons and arrows are changed together in the first pass (the drawing code expects it).
    auto inHand = [](TESForm* f) { return f->typeID == kFormType_Weapon || f->typeID == kFormType_Ammo; };
    static std::set<UInt64> s_stageTried; // (avatar, item), bit 31 = taken off
    const UInt64 stageKey = (UInt64)avatar->refID << 32;
    int off = 0, on = 0;
    for (int i = 0; i < wornCount; ++i) {
        TESForm* f = Contains(wanted, peer.equipCount, worn[i]) ? nullptr : kLookupFormByID(worn[i]);
        if (f && !inHand(f)) ++off;
    }
    for (int i = 0; i < peer.equipCount; ++i) {
        TESForm* f = !wanted[i] || Contains(worn, wornCount, wanted[i]) ? nullptr : kLookupFormByID(wanted[i]);
        if (f && !inHand(f)) ++on;
    }
    bool staged = g_equipMore;
    if (newList || !g_equipMore) {
        staged = off > 0 && off + on > 2;
        g_equipPasses = 0;
        g_equipStageNew = newList;
        if (!g_equipMore) g_equipStageChanged = false;
        s_stageTried.clear();
        if (staged && newList) LogF("[EQUIP] Avatar %08X: %d pieces off and %d on, one at a time", avatar->refID, off, on);
    }
    bool more = false;
    int pieces = 0;
    if (staged && ++g_equipPasses > 30) staged = false; // never endless
    // True when this piece must not be touched in this pass.
    auto later = [&](TESForm* f, bool takeOff) {
        if (!staged || inHand(f)) return false;
        UInt64 k = stageKey | (takeOff ? 0x80000000ull : 0ull) | (f->refID & 0x7FFFFFFFull);
        if (s_stageTried.count(k)) return true; // done or refused: the 2 s check looks at it again
        if (pieces) { more = true; return true; }
        s_stageTried.insert(k);
        ++pieces;
        return false;
    };
    for (int i = 0; i < wornCount; ++i) {
        if (Contains(wanted, peer.equipCount, worn[i])) continue;
        TESForm* form = kLookupFormByID(worn[i]);
        if (!form) continue;
        if (later(form, true)) continue;
        // v0.46: a drawn weapon goes back to its sheath bone first, the way the engine swaps weapons:
        // removed while in the hand, its mesh stayed there until the next 3D rebuild.
        if (form->typeID == kFormType_Weapon && AvatarWeaponOut(avatar, -1) == 1) {
            int moved = MoveWeapon(avatar, false);
            if (moved != 1) { AvatarWeaponOut(avatar, 0); g_equipRedraw = 2; }
            else if (!g_equipRedraw) g_equipRedraw = 1;
            LogV("[EQUIP] avatar %08X: drawn weapon %08X put away before it is removed (result %d)", avatar->refID, form->refID, moved);
        }
        // v0.46: weapons and arrows are equipped locked; a locked item cannot be removed (v0.11).
        if (WornLock(avatar, worn[i], true) == 1) LogV("[EQUIP] avatar %08X: equip lock of %08X removed", avatar->refID, worn[i]);
        ThisStdCall(kActor_UnequipItem, actor, form, (UInt32)1, (ExtraDataList*)nullptr, (UInt32)0, false, (UInt32)0);
        ++removed;
    }
    for (int i = 0; i < peer.equipCount; ++i) {
        if (!wanted[i] || Contains(worn, wornCount, wanted[i])) { if (!wanted[i]) ++missing; continue; }
        TESForm* form = kLookupFormByID(wanted[i]);
        if (!form || !IsSyncedItemType(form->typeID)) { ++missing; continue; }
        int& tries = s_attempts[((UInt64)avatar->refID << 32) | form->refID];
        if (tries >= 4) {
            if (tries == 4) {
                ++tries;
                LogF("[EQUIP] avatar %08X never shows %08X (type %d) as worn after 4 tries: giving up on it",
                     avatar->refID, form->refID, form->typeID);
            }
            continue;
        }
        if (later(form, false)) continue;
        ++tries;
        if (AddedCount(avatar, form->refID) <= 0) GiveItem(avatar, form);
        // v0.41: a weapon given while the actor held its weapon out never showed as worn (bow after a
        // sword): the weapon-out state is put back to "sheathed" first; the 2 s check draws it again.
        bool weapon = form->typeID == kFormType_Weapon;
        if (weapon && AvatarWeaponOut(avatar, -1) == 1) {
            // v0.46: put away the engine's way (bare hands: only the state and the animation set), and
            // the caller takes the new weapon in hand without animation and without a rebuild.
            int moved = MoveWeapon(avatar, false);
            if (moved != 1) AvatarWeaponOut(avatar, 0);
            if (!g_equipRedraw) g_equipRedraw = 1;
            LogV("[EQUIP] avatar %08X: weapon state set to sheathed before equipping %08X (result %d)", avatar->refID, form->refID, moved);
        }
        // v0.46: weapons and arrows are equipped locked, so the engine cannot take them off by itself
        // (it did at every draw: the avatar of a player holding a bow showed bare fists). The lock is
        // removed before our own UnequipItem. Other items stay unlocked: in v0.11 a locked item could
        // no longer be removed, so the avatar kept its first outfit; the 2 s re-check above undoes
        // any change the NPC's AI makes by itself.
        bool lock = weapon || form->typeID == kFormType_Ammo;
        if (tries == 1) {
            if (lock) ThisStdCall(kActor_EquipItem, actor, form, (UInt32)1, (ExtraDataList*)nullptr, (UInt32)1, true);
            else ThisStdCall(kActor_EquipItem, actor, form, (UInt32)1, (ExtraDataList*)nullptr, (UInt32)0, false);
        } else {
            // v0.41: the engine call did not take: the console command on the retries.
            char cmd[48];
            sprintf_s(cmd, "EquipItem %08X %d 1", form->refID, lock ? 1 : 0);
            RunOnRef(avatar, cmd);
            LogV("[EQUIP] avatar %08X: EquipItem %08X by console (try %d)", avatar->refID, form->refID, tries);
        }
        if (lock) {
            int state = WornLock(avatar, form->refID, false);
            LogV("[EQUIP] avatar %08X: %08X (type %d) equipped, try %d: %s", avatar->refID, form->refID, form->typeID, tries,
                 state == 1 ? "worn and locked" : (state == 0 ? "worn, not locked" : "not worn yet"));
        }
        ++equipped;
    }
    // Log news, or a change in what had to be fixed, not the same line every 2 s.
    static int s_lastRemoved = -1, s_lastEquipped = -1;
    bool sameAsBefore = removed == s_lastRemoved && equipped == s_lastEquipped;
    s_lastRemoved = removed; s_lastEquipped = equipped;
    if (newList || ((removed || equipped) && !sameAsBefore))
        LogF("[EQUIP] Avatar %08X <- peer %u: %d items wanted, %d equipped, %d removed, %d unknown (add=%s)",
            avatar->refID, peer.id, peer.equipCount, equipped, removed, missing,
            g_addMode == kAdd_Console ? "console" : "engine");
    if (removed || equipped) LogEquipState(avatar, "after the equipment pass");
    g_appliedEquipPeer = peer.id;
    g_appliedEquipVersion = peer.equipVersion;
    g_equipMore = more;
    g_equipStageChanged = g_equipStageChanged || removed > 0 || equipped > 0;
    g_equipListApplied = !more && g_equipStageNew && g_equipStageChanged; // v0.28: a real change, not the 2 s re-check
    if (!more) { g_equipStageNew = false; g_equipStageChanged = false; }
    return removed > 0 || equipped > 0;
}

// ---------------------------------------------------------------- quests (game thread only)
// Every quest form is listed by the DataHandler (SDK: DataHandler** at 0x00B33A98,
// tList<TESQuest> quests at offset 0x84). TESQuest::stageIndex is the current stage.
static void** const kDataHandlerAddr = (void**)0x00B33A98;
static const UInt32 kDataHandler_Quests = 0x84;
static const int kMaxQuests = 4096;
static TESQuest* g_questPtrs[kMaxQuests];
static std::map<UInt32, UInt8> g_questStages;  // last stage seen per quest
static DWORD g_lastQuestCheckTick = 0;

static int CollectQuestsRaw() {
    void* dataHandler = *kDataHandlerAddr;
    if (!dataHandler) return 0;
    int count = 0;
    for (RawNode* n = reinterpret_cast<RawNode*>(static_cast<UInt8*>(dataHandler) + kDataHandler_Quests);
         n && count < kMaxQuests; n = n->next) {
        auto* form = static_cast<TESForm*>(n->item);
        if (form && form->typeID == kFormType_Quest) g_questPtrs[count++] = static_cast<TESQuest*>(form);
    }
    return count;
}
static int CollectQuests() {
    __try { return CollectQuestsRaw(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static bool QuestExcluded(UInt32 id) {
    for (int i = 0; i < g_cfgQuestExcludeCount; ++i) if (g_cfgQuestExclude[i] == id) return true;
    if (g_cfgExcludeScenes) for (UInt32 q : kSceneQuests) if (q == id) return true;
    return false;
}

// Editor ID (e.g. "MQ01") when the game kept it, otherwise the hex form ID.
static void QuestName(TESQuest* quest, char* out, size_t size) {
    const char* name = quest->editorName.m_data;
    bool ok = name && quest->editorName.m_dataLen > 0 && quest->editorName.m_dataLen < 64;
    for (UInt16 i = 0; ok && i < quest->editorName.m_dataLen; ++i)
        if (!isalnum((unsigned char)name[i]) && name[i] != '_') ok = false;
    if (ok) strncpy_s(out, size, name, quest->editorName.m_dataLen);
    else sprintf_s(out, size, "%08X", quest->refID);
}

static void ResetQuestBaseline() {
    g_questBaselineReady = false;
    EnterCriticalSection(&g_lock);
    g_questQueueCount = 0;
    LeaveCriticalSection(&g_lock);
}

// Once a second: send every quest whose stage went up since the last scan.
// The first scan after a connect or a load only records the stages (no catch-up).
static bool CheckLocalQuests(DWORD now) {
    if (!g_cfgQuestSync || (DWORD)(now - g_lastQuestCheckTick) < 1000) return true;
    g_lastQuestCheckTick = now;
    int count = CollectQuests();
    if (count < 0) { WriteLog("[QUEST] Could not read the quest list"); return true; }
    bool baseline = !g_questBaselineReady;
    if (baseline) g_questStages.clear();
    for (int i = 0; i < count; ++i) {
        TESQuest* quest = g_questPtrs[i];
        UInt32 id = quest->refID;
        UInt8 stage = quest->stageIndex;
        auto it = g_questStages.find(id);
        UInt8 old = it == g_questStages.end() ? 0 : it->second;
        g_questStages[id] = stage;
        if (baseline || stage <= old || QuestExcluded(id)) continue;
        char name[64], payload[128];
        QuestName(quest, name, sizeof(name));
        sprintf_s(payload, "{\"type\":\"quest\",\"quest\":\"%08X\",\"stage\":%u}\n", id, (unsigned)stage);
        if (!SendLine(payload)) return false;
        LogF("[QUEST] Sent %s (%08X) stage %u", name, id, (unsigned)stage);
    }
    if (baseline) {
        g_questBaselineReady = true;
        LogF("[QUEST] Tracking %d quests (current stages recorded, only new progress is shared)", count);
    }
    return true;
}

// Applies stages received from the other player with the engine's own SetStage,
// so stage scripts, journal entries and rewards run normally on this PC too.
static void ApplyQueuedQuests() {
    static QuestUpdate pending[512];
    int count;
    // v0.53: not on horseback. A stage script that moves the player crashes the game while they ride
    // (Knights of the Nine checks it before its vision of Pelinal; a stage received from another PC
    // skipped that check). The stages wait until the player is on foot.
    TESObjectREFR* rider = GetPlayerRef();
    if (rider && g_questQueueCount > 0 && EvalCondition("IsRidingHorse", rider, 0) != 0) {
        static DWORD s_note = 0;
        DWORD now = GetTickCount();
        if ((DWORD)(now - s_note) > 30000) {
            s_note = now;
            LogF("[QUEST] %d quest stage(s) from another player wait until you get off your horse", g_questQueueCount);
        }
        return;
    }
    EnterCriticalSection(&g_lock);
    count = g_questQueueCount < 10 ? g_questQueueCount : 10; // a catch-up can bring hundreds: 10 per frame
    memcpy(pending, g_questQueue, count * sizeof(QuestUpdate));
    memmove(g_questQueue, g_questQueue + count, (g_questQueueCount - count) * sizeof(QuestUpdate));
    g_questQueueCount -= count;
    LeaveCriticalSection(&g_lock);
    for (int i = 0; i < count; ++i) {
        const QuestUpdate& u = pending[i];
        if (!g_cfgQuestSync || QuestExcluded(u.quest)) {
            LogF("[QUEST] Ignored %08X stage %u from peer %u (sync off or excluded)", u.quest, (unsigned)u.stage, u.peer);
            continue;
        }
        TESForm* form = kLookupFormByID(u.quest);
        if (!form || form->typeID != kFormType_Quest) {
            LogF("[QUEST] Unknown quest %08X from peer %u (different mods or load order?)", u.quest, u.peer);
            continue;
        }
        TESQuest* quest = static_cast<TESQuest*>(form);
        char name[64];
        QuestName(quest, name, sizeof(name));
        if (quest->stageIndex >= u.stage) {
            LogV("[QUEST] %s already at stage %u (received %u), nothing to do", name, (unsigned)quest->stageIndex, (unsigned)u.stage);
            continue;
        }
        char cmd[96];
        sprintf_s(cmd, "SetStage %s %u", name, (unsigned)u.stage);
        if (g_console && g_console->RunScriptLine2) g_console->RunScriptLine2(cmd, nullptr, true);
        // Record the result so the scan does not send this stage back.
        g_questStages[u.quest] = quest->stageIndex;
        LogF("[QUEST] %s from peer %u -> stage now %u%s", cmd, u.peer, (unsigned)quest->stageIndex,
            quest->stageIndex >= u.stage ? "" : " (SetStage had no effect)");
    }
}

// Movement style from the player's speed and direction relative to where they face.
// Oblivion heading: rotZ in radians, clockwise from north (+Y), so
// forward = (sin, cos) and right = (cos, -sin).
static const double kIdleSpeed = 30.0;   // game units per second
static const double kRunSpeed = 200.0;   // walking is roughly 80-180, running 250+
static float g_animLastPos[3] = {};
static DWORD g_animLastTick = 0;
static char g_localAnim[16] = "idle";
static char g_localAnimCandidate[16] = "idle";

static const char* ClassifyMovement(double vx, double vy, double heading) {
    double speed = sqrt(vx * vx + vy * vy);
    if (speed < kIdleSpeed) return "idle";
    double forward = vx * sin(heading) + vy * cos(heading);
    double right = vx * cos(heading) - vy * sin(heading);
    bool run = speed > kRunSpeed;
    if (fabs(forward) >= fabs(right))
        return forward >= 0 ? (run ? "run" : "walk") : (run ? "runback" : "back");
    return right >= 0 ? (run ? "runright" : "right") : (run ? "runleft" : "left");
}

// v0.20: movement keys as the engine sees them (HighProcess::movementFlags: forward 1,
// back 2, left 4, right 8, walk 0x100, run 0x200, swim 0x800), -1 if unknown.
static int g_localMoveFlags = -1;
static bool g_moveFlagsSeen = false; // a direction bit was seen once: the flags can be trusted

static const char* AnimFromMoveFlags(int mf, double speed) {
    bool run = (mf & 0x200) != 0 || speed > kRunSpeed;
    if (mf & 1) return run ? "run" : "walk";
    if (mf & 2) return run ? "runback" : "back";
    if (mf & 4) return run ? "runleft" : "left";
    if (mf & 8) return run ? "runright" : "right";
    return nullptr;
}

static const char* UpdateLocalAnim(const float* p, double heading, bool inCellChange) {
    DWORD now = GetTickCount();
    DWORD dt = now - g_animLastTick;
    // Movement keys held: the animation is known at once, no speed guess (no delay, no flicker).
    double keySpeed = 0;
    if (g_animLastTick && dt >= 20 && dt < 1000 && !inCellChange) {
        double vx = (p[0] - g_animLastPos[0]) * 1000.0 / dt, vy = (p[1] - g_animLastPos[1]) * 1000.0 / dt;
        keySpeed = sqrt(vx * vx + vy * vy);
    }
    const char* fromKeys = g_localMoveFlags > 0 ? AnimFromMoveFlags(g_localMoveFlags, keySpeed) : nullptr;
    if (fromKeys) {
        if (strcmp(fromKeys, g_localAnim) != 0) {
            strcpy_s(g_localAnim, fromKeys);
            LogV("[ANIM] local movement: %s (keys %04X)", fromKeys, g_localMoveFlags);
        }
        strcpy_s(g_localAnimCandidate, fromKeys);
        if (!g_animLastTick || dt >= 50) {
            g_animLastPos[0] = p[0]; g_animLastPos[1] = p[1]; g_animLastPos[2] = p[2];
            g_animLastTick = now;
        }
        return g_localAnim;
    }
    if (g_animLastTick && dt >= 50 && dt < 1000 && !inCellChange) {
        double vx = (p[0] - g_animLastPos[0]) * 1000.0 / dt;
        double vy = (p[1] - g_animLastPos[1]) * 1000.0 / dt;
        const char* anim = ClassifyMovement(vx, vy, heading);
        // No key held but moving (on a horse, pushed, sliding): speed decides. No key and
        // slow: stop at once.
        if (g_moveFlagsSeen && strcmp(anim, "idle") != 0 && sqrt(vx * vx + vy * vy) < 120.0) anim = "idle";
        // Change only after two samples agree, so speed jitter does not flicker.
        if ((strcmp(anim, g_localAnimCandidate) == 0 || (g_moveFlagsSeen && strcmp(anim, "idle") == 0)) &&
            strcmp(anim, g_localAnim) != 0) {
            strcpy_s(g_localAnim, anim);
            LogV("[ANIM] local movement: %s (speed %.0f)", anim, sqrt(vx * vx + vy * vy));
        }
        strcpy_s(g_localAnimCandidate, anim);
    }
    if (!g_animLastTick || dt >= 50) {
        g_animLastPos[0] = p[0]; g_animLastPos[1] = p[1]; g_animLastPos[2] = p[2];
        g_animLastTick = now;
    }
    return g_localAnim;
}

// ---- combat, magic and stealth (v0.15)
// Offsets from the xOBSE SDK: Actor::process at 0x58 (a HighProcess for the player),
// HighProcess::currentAction (SInt16) at 0x1F4 and movementFlags (UInt16) at 0x1FC,
// MiddleHighProcess::animData at 0x17C, PlayerCharacter::firstPersonAnimData at 0x5CC,
// ActorAnimData::animSequences[5] at 0xA0, BSAnimGroupSequence::animGroup at 0x68,
// TESAnimGroup::animGroup (UInt8, TESAnimGroup::kAnimGroup_xxx) at 0x08.
enum { kFlag_Sneak = 1, kFlag_Weapon = 2, kFlag_Acting = 4, kFlag_Female = 8, kFlag_Dead = 16, kFlag_Swim = 32,
       kFlag_Down = 64 }; // v0.48: down and waiting for a revive (sent with kFlag_Dead: the avatar lies down)
static int g_localArrowSeq = 0;       // v0.20: +1 per arrow the local player shot

// Equipped arrows: the process's GetEquippedAmmoData(1) (vtable +0xF4) gives the
// inventory entry (ExtraContainerChanges::EntryData: countDelta, type).
static bool ReadEquippedAmmoRaw(TESObjectREFR* a, UInt32& ammo, int& count) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return false;
    UInt32 fn = (*(UInt32**)proc)[0xF4 / 4];
    auto* e = (ExtraContainerChanges::EntryData*)ThisStdCall(fn, proc, (UInt32)1);
    ammo = e && e->type ? e->type->refID : 0;
    count = e ? e->countDelta : 0;
    return true;
}
static bool ReadEquippedAmmo(TESObjectREFR* a, UInt32& ammo, int& count) {
    if (!a) return false;
    __try { return ReadEquippedAmmoRaw(a, ammo, count); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The player's sex picks the avatar the other PC creates (man or woman).
static bool LocalPlayerFemaleRaw(TESObjectREFR* player) {
    TESNPC* npc = player && player->baseForm ? static_cast<TESNPC*>(player->baseForm) : nullptr;
    return npc && npc->actorBaseData.IsFemale();
}
static bool LocalPlayerFemale(TESObjectREFR* player) {
    __try { return LocalPlayerFemaleRaw(player); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- health, magicka, fatigue (v0.16)
// Actor value codes 8/9/10. Current value: Actor::GetActorValue (virtual, as OBSE's
// GetActorValueC); base value: Actor::GetBaseActorValue at 0x005F1910 (SDK).
static const char* const kStatNames[3] = {"Health", "Magicka", "Fatigue"};
static bool ReadActorStatsRaw(TESObjectREFR* ref, float* out) {
    Actor* a = static_cast<Actor*>(ref);
    for (int i = 0; i < 3; ++i) {
        out[i * 2] = (float)a->GetActorValue(8 + i);
        out[i * 2 + 1] = (float)ThisStdCall(0x005F1910, a, 8 + i);
    }
    return true;
}
static bool ReadActorStats(TESObjectREFR* ref, float* out) {
    if (!ref || (ref->typeID != kFormType_ACHR && ref->typeID != kFormType_ACRE && ref->refID != 0x14)) return false;
    __try { return ReadActorStatsRaw(ref, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static float ReadHealth(TESObjectREFR* ref) {
    float s[6];
    return ReadActorStats(ref, s) ? s[0] : -1.0f;
}
// ---- horses (v0.17). Actor::horseOrRider at 0xD4 (SDK, used by xOBSE GetHorse/GetRider).
static TESObjectREFR* HorseOrRiderRaw(TESObjectREFR* a) { return *(TESObjectREFR**)((char*)a + 0xD4); }
static TESObjectREFR* HorseOrRider(TESObjectREFR* a) {
    if (!a) return nullptr;
    __try { return HorseOrRiderRaw(a); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static UInt32 RiddenHorseBase(TESObjectREFR* player) {
    TESObjectREFR* h = HorseOrRider(player);
    __try { return h && h->baseForm ? h->baseForm->refID : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Damage we apply ourselves (ModAV2) must not be reported again as a hit.
static int g_ownDamageDepth = 0;
static void ModStat(TESObjectREFR* ref, int stat, int amount) {
    if (!ref || !amount) return;
    char cmd[48];
    sprintf_s(cmd, "ModAV2 %s %d", kStatNames[stat], amount);
    ++g_ownDamageDepth;
    RunOnRef(ref, cmd);
    --g_ownDamageDepth;
}
static const UInt16 kMove_Jump = 0x1000, kMove_Sneak = 0x0400;

// Animation groups that are one-off actions, in priority order. The name is what
// PlayGroup takes; it is also the only thing a peer may ask the avatar to play.
static const struct { UInt8 group; const char* name; } kActionGroups[] = {
    {22, "AttackPower"}, {23, "AttackForwardPower"}, {24, "AttackBackPower"},
    {25, "AttackLeftPower"}, {26, "AttackRightPower"},
    {20, "AttackLeft"}, {21, "AttackRight"}, {19, "AttackBow"},
    {34, "CastSelf"}, {35, "CastTouch"}, {36, "CastTarget"},
    {37, "CastSelf"}, {38, "CastTouch"}, {39, "CastTarget"},   // the "Alt" variants
    {28, "BlockHit"}, {29, "BlockAttack"}, {27, "BlockIdle"},
    {30, "Recoil"}, {31, "Stagger"},
    {11, "DodgeForward"}, {12, "DodgeBack"}, {13, "DodgeLeft"}, {14, "DodgeRight"},
    {17, "Equip"}, {18, "Unequip"},
    {40, "JumpStart"},
};

static bool IsKnownAction(const char* name) {
    for (auto& a : kActionGroups) if (strcmp(a.name, name) == 0) return true;
    return false;
}

static void CollectGroupsRaw(char* animData, UInt64& groups) {
    if (!animData) return;
    for (int i = 0; i < 5; ++i) {
        char* seq = *(char**)(animData + 0xA0 + 4 * i);
        if (!seq) continue;
        char* grp = *(char**)(seq + 0x68);
        if (!grp) continue;
        UInt8 g = *(UInt8*)(grp + 0x08);
        if (g < 64) groups |= 1ull << g;
    }
}

struct LocalActionSample { int action; UInt16 moveFlags; UInt64 groups; };

static bool ReadLocalActionRaw(TESObjectREFR* player, LocalActionSample& s) {
    char* proc = *(char**)((char*)player + 0x58);
    if (!proc) return false;
    s.action = *(SInt16*)(proc + 0x1F4);
    s.moveFlags = *(UInt16*)(proc + 0x1FC);
    s.groups = 0;
    CollectGroupsRaw(*(char**)(proc + 0x17C), s.groups);
    CollectGroupsRaw(*(char**)((char*)player + 0x5CC), s.groups);
    return true;
}
static bool ReadLocalAction(TESObjectREFR* player, LocalActionSample& s) {
    __try { return ReadLocalActionRaw(player, s); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Vanilla condition function IsWeaponOut, called through its eval handler.
static const CommandInfo* g_isWeaponOutCmd = nullptr;
static int IsWeaponOutRaw(TESObjectREFR* player) {
    double r = 0;
    if (!g_isWeaponOutCmd || !g_isWeaponOutCmd->eval) return -1;
    g_isWeaponOutCmd->eval(player, nullptr, nullptr, &r);
    return r != 0 ? 1 : 0;
}
static int IsWeaponOut(TESObjectREFR* player) {
    __try { return IsWeaponOutRaw(player); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_isWeaponOutCmd = nullptr; return -1; }
}

static char g_localAct[24] = "";      // last action started by the local player
static int g_localActSeq = 0;         // +1 at each new action (same attack twice = 2 plays)
static int g_localFlags = 0;
static bool g_localWeaponGuess = false; // used only if IsWeaponOut is unavailable
static bool g_localWasJumping = false;

// Called every frame: short actions (an attack is ~0.4 s) are not missed between sends.
static void PollLocalAction() {
    TESObjectREFR* player = GetPlayerRef();
    LocalActionSample s;
    if (!player || !ReadLocalAction(player, s)) { g_localMoveFlags = -1; return; }
    g_localMoveFlags = s.moveFlags;
    if (s.moveFlags & 0x0F) g_moveFlagsSeen = true;
    const char* act = nullptr;
    for (auto& a : kActionGroups)
        if (s.groups & (1ull << a.group)) { act = a.name; break; }
    if (!act) {
        // No animation found (e.g. very first frames): fall back on the engine action.
        switch (s.action) {
        case 4: case 5: act = "AttackBow"; break;
        case 6: act = "BlockIdle"; break;
        case 7: act = "Recoil"; break;
        case 8: act = "Stagger"; break;
        }
    }
    // Jump: the engine's jump flag never showed up for the player (v0.17 logs), so also
    // watch the vertical speed: going up faster than 230 units/s is a jump, not stairs.
    static float s_lastZ = 0;
    static DWORD s_lastZTick = 0, s_jumpTick = 0;
    DWORD nowTick = GetTickCount();
    float* pos = player->GetPos();
    bool rising = false;
    if (pos && s_lastZTick && (DWORD)(nowTick - s_lastZTick) >= 30) {
        DWORD dt = nowTick - s_lastZTick;
        rising = dt < 500 && (pos[2] - s_lastZ) * 1000.0f / dt > 230.0f;
    }
    if (pos && (!s_lastZTick || (DWORD)(nowTick - s_lastZTick) >= 30)) { s_lastZ = pos[2]; s_lastZTick = nowTick; }
    bool jumping = (s.moveFlags & kMove_Jump) != 0 || (rising && (DWORD)(nowTick - s_jumpTick) > 800);
    if (rising) s_jumpTick = nowTick;
    if (!act && jumping && !g_localWasJumping) act = "JumpStart";
    g_localWasJumping = jumping || rising;

    static char s_current[24] = ""; // action playing on the previous frame
    if (act && strcmp(act, s_current) != 0) {
        strcpy_s(g_localAct, act);
        ++g_localActSeq;
        if (strncmp(act, "Attack", 6) == 0) g_localAttackTick = nowTick;
        LogF("[ACTION] local: %s (#%d)", act, g_localActSeq);
    }
    strcpy_s(s_current, act ? act : "");

    if (s.action == 0 || (act && strcmp(act, "Equip") == 0)) g_localWeaponGuess = true;
    if (s.action == 1 || (act && strcmp(act, "Unequip") == 0)) g_localWeaponGuess = false;
    if (act && (strncmp(act, "Attack", 6) == 0 || strncmp(act, "Block", 5) == 0)) g_localWeaponGuess = true;
    int weaponOut = IsWeaponOut(player);
    bool weapon = weaponOut < 0 ? g_localWeaponGuess : weaponOut == 1;

    // v0.20 arrows: the equipped arrow stack shrinks by one right after a bow attack.
    static DWORD s_bowTick = 0;
    static UInt32 s_ammo = 0;
    static int s_ammoCount = 0;
    if ((s.groups & (1ull << 19)) || s.action == 4 || s.action == 5) s_bowTick = nowTick;
    UInt32 ammo = 0;
    int ammoCount = 0;
    if (ReadEquippedAmmo(player, ammo, ammoCount)) {
        if (ammo && ammo == s_ammo && ammoCount < s_ammoCount && (DWORD)(nowTick - s_bowTick) < 3000) {
            ++g_localArrowSeq;
            LogV("[ARROW] you shot an arrow (%08X, #%d)", ammo, g_localArrowSeq);
        }
        s_ammo = ammo;
        s_ammoCount = ammoCount;
    }
    float hp[6] = {};
    bool dead = ReadActorStats(player, hp) && hp[0] <= 0.0f;
    int flags = ((s.moveFlags & kMove_Sneak) ? kFlag_Sneak : 0) | (weapon ? kFlag_Weapon : 0) |
                (act ? kFlag_Acting : 0) | (LocalPlayerFemale(player) ? kFlag_Female : 0) |
                ((dead || g_localDown) ? kFlag_Dead : 0) | (g_localDown ? kFlag_Down : 0) |
                ((s.moveFlags & 0x0800) ? kFlag_Swim : 0);
    if ((flags ^ g_localFlags) & (kFlag_Sneak | kFlag_Weapon))
        LogF("[ACTION] local: sneak %s, weapon %s", (flags & kFlag_Sneak) ? "on" : "off",
             (flags & kFlag_Weapon) ? "out" : "away");
    g_localFlags = flags;
}

static char g_animLastCell[16] = {};
static bool SendPlayerState() {
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return false;
    float* p = player->GetPos();
    if (!p || !std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) return false;
    double heading = std::isfinite(player->rotZ) ? player->rotZ : 0.0;
    double yawDeg = heading * 57.29577951308232;
    char cell[16];
    GetCellKey(player, cell);
    bool cellChanged = strcmp(cell, g_animLastCell) != 0;
    strcpy_s(g_animLastCell, cell);
    const char* anim = UpdateLocalAnim(p, heading, cellChanged);
    float st[6] = {};
    ReadActorStats(player, st);
    char horse[12] = "", horseRef[32] = "";
    UInt32 horseBase = RiddenHorseBase(player);
    if (horseBase) {
        sprintf_s(horse, "%08X", horseBase);
        TESObjectREFR* h = HorseOrRider(player);
        if (h && (h->refID >> 24) != 0xFF) sprintf_s(horseRef, ",\"hr\":\"%08X\"", h->refID);
    }
    static UInt32 s_seq = 0;
    double pitch = std::isfinite(player->rotX) ? player->rotX * 57.29577951308232 : 0.0;
    // v0.23: sitting or sleeping on furniture (chair, bench, bed): the avatar does the same there.
    char furniture[64] = "";
    int sitState = 0, furMarker = 0x7F;
    UInt32 furRef = 0;
    if (ReadLocalSit(player, &sitState, &furRef, &furMarker) && furRef && (furRef >> 24) != 0xFF &&
        (sitState == 3 || sitState == 4 || sitState == 8 || sitState == 9))
        sprintf_s(furniture, ",\"fur\":\"%08X\",\"fm\":%d,\"ss\":%d", furRef, furMarker & 0x7F, sitState);
    // v0.25: the menu we have open (dialogue, barter, training...): an icon above our avatar there.
    int topMenu = TopMenuSafe();
    if (topMenu > 0 && topMenu < 2000) sprintf_s(furniture + strlen(furniture), sizeof(furniture) - strlen(furniture), ",\"mnu\":%d", topMenu);
    char body[760];
    sprintf_s(body,
        "\"seq\":%u,\"state\":{\"cell\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"z\":%.2f,\"yaw\":%.1f,\"anim\":\"%s\","
        "\"act\":\"%s\",\"aseq\":%d,\"flags\":%d,\"stats\":[%.0f,%.0f,%.0f,%.0f,%.0f,%.0f],\"horse\":\"%s\","
        "\"pitch\":%.1f,\"arw\":%d%s%s}}\n",
        ++s_seq, cell, (double)p[0], (double)p[1], (double)p[2], yawDeg, anim, g_localAct, g_localActSeq, g_localFlags,
        (double)st[0], (double)st[1], (double)st[2], (double)st[3], (double)st[4], (double)st[5], horse, pitch,
        g_localArrowSeq, horseRef, furniture);
    char payload[820];
    // v0.20: by UDP once the server answered there; one state per second still goes by TCP
    // (the server keeps it for newcomers, and it covers lost UDP packets).
    static DWORD s_lastTcp = 0;
    DWORD now = GetTickCount();
    LONG token = InterlockedCompareExchange(&g_udpToken, 0, 0);
    if (InterlockedCompareExchange(&g_udpOk, 0, 0) == 2 && token) {
        sprintf_s(payload, "{\"type\":\"state\",\"tok\":%lu,%s", (unsigned long)(UInt32)token, body);
        SendUdp(payload);
        if ((DWORD)(now - s_lastTcp) < 1000) return true;
    }
    s_lastTcp = now;
    sprintf_s(payload, "{\"type\":\"state\",%s", body);
    return SendLine(payload);
}

// Lowest-id peer with a state younger than 2 s.
static bool GetFollowedPeer(PeerState& out) {
    bool found = false;
    DWORD now = GetTickCount();
    EnterCriticalSection(&g_lock);
    for (auto& p : g_peers) {
        if (!p.active || !p.hasState || (DWORD)(now - p.tick) > 2000) continue;
        if (g_followPeerId && p.id != g_followPeerId) continue; // v0.20: this avatar's own player
        if (!found || p.id < out.id) { out = p; found = true; }
    }
    LeaveCriticalSection(&g_lock);
    return found;
}

static const DWORD kInterpDelayMs = 100;   // one send interval behind real time
static char g_avatarAnim[16] = {};         // animation last played on the avatar
static int g_avatarFlags = -1;             // sneak/weapon applied to the avatar (-1 = apply again)
static int g_avatarActSeq = -1;            // last action counter seen (-1 = do not replay the old one)
static DWORD g_avatarActTick = 0;          // when the avatar started its current action
static bool g_avatarActing = false;        // an attack/spell/block is playing: no walk animation

static DWORD g_avatarFreeUntil = 0;       // avatar briefly not restrained so its AI draws/sheathes
static void RemoveAvatarHorse(const char* why);
static DWORD g_avatarStatsTick = 0;        // last health/magicka/fatigue update of the avatar
static int g_avatarBaseSet[3] = {-1, -1, -1}; // max values already given to the avatar (SetAV)
static bool g_avatarEssential = false;     // SetRefEssential sent (the avatar must not die here)
static float g_avatarHealthSeen = -1.0f;   // v0.42: the avatar's health after our last adjustment (-1 = unknown)
static bool g_avatarDown = false;          // v0.20: the other player is dead (avatar knocked out)
static DWORD g_avatarDownTick = 0;
static DWORD g_avatarBlockEnd = 0;         // v0.20: when the other player stopped blocking
static int g_avatarArrowSeq = -1;          // v0.20: last arrow counter seen (-1 = do not shoot an old one)
static unsigned g_avatarSheetVer = 0;      // v0.20: character sheet version given to the avatar
static bool g_avatarSwim = false;          // v0.20: swimming animations in use
static int g_avatarBountySeen = -1;        // v0.20: bounty of this avatar's player at its previous sheet
static UInt32 g_avatarCloneBase = 0;       // v0.20: this avatar's own NPC base (copy of Male/Female)
static char g_avatarNameSet[32] = "";     // v0.41: the player's name given to that base (SetName)

// New avatar, avatar shown again or new game: apply sneak/weapon again, skip old actions.
// restrainAgain: the avatar was let free to draw its weapon; restrain it now.
static void ResetAvatarActionState(bool restrainAgain = true) {
    if (g_avatarFreeUntil && restrainAgain && g_cfgRestrainAvatar) RunOnRef(ResolveAvatar(), "SetRestrained 1");
    g_avatarFreeUntil = 0;
    g_avatarStatsTick = 0;
    g_avatarHealthSeen = -1.0f;
    g_avatarBaseSet[0] = g_avatarBaseSet[1] = g_avatarBaseSet[2] = -1;
    g_avatarEssential = false;
    g_avatarFlags = -1;
    g_avatarActSeq = -1;
    g_avatarActing = false;
    g_avatarDown = false;
    g_avatarArrowSeq = -1;
    g_avatarSheetVer = 0;
    g_avatarSwim = false;
    g_avatarBountySeen = -1;
}

// ---- v0.20 arrows: the avatar shoots a real arrow the way the engine does for a bow release:
// ArrowProjectile constructor 0x60C940 (thiscall, shooter, position x/y/z, heading, pitch in
// radians, power 0..1, ammo entry, bow entry), memory from FormHeap_Allocate 0x401F00, then
// registered with the process manager (0x673A90 on 0xB3BD00). Ammo/bow entries come from the
// process (vtable +0xF4 GetEquippedAmmoData, +0xEC GetEquippedWeaponData).
typedef void* (__cdecl* _FormHeapAlloc)(UInt32);
static const _FormHeapAlloc kFormHeapAlloc = (_FormHeapAlloc)0x00401F00;
static int FireArrowRaw(TESObjectREFR* a, float yawDeg, float pitchDeg) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return -1;
    UInt32* vt = *(UInt32**)proc;
    auto* ammo = (ExtraContainerChanges::EntryData*)ThisStdCall(vt[0xF4 / 4], proc, (UInt32)1);
    auto* bow = (ExtraContainerChanges::EntryData*)ThisStdCall(vt[0xEC / 4], proc, (UInt32)1);
    if (!ammo || !ammo->type || ammo->type->typeID != kFormType_Ammo) return -2;
    float* pos = a->GetPos();
    float h = (float)(yawDeg * 0.017453292519943295), pitch = (float)(pitchDeg * 0.017453292519943295);
    float x = pos[0] + sinf(h) * 40.0f, y = pos[1] + cosf(h) * 40.0f, z = pos[2] + 110.0f;
    void* mem = kFormHeapAlloc(0x9C);
    if (!mem) return -3;
    UInt32 proj = ThisStdCall(0x0060C940, mem, a, x, y, z, h, pitch, 1.0f, ammo, bow);
    if (!proj) return -3;
    ThisStdCall(0x00673A90, (void*)0x00B3BD00, (void*)proj, (UInt32)0, (UInt32)0, (UInt32)0, (UInt32)0);
    return 1;
}
struct ArrowJob { UInt32 ref; float yaw, pitch; DWORD due; };
static std::vector<ArrowJob> g_arrowJobs;
static void FireArrow(TESObjectREFR* a, float yawDeg, float pitchDeg);
static void UpdateArrowJobs(DWORD now) {
    for (size_t i = 0; i < g_arrowJobs.size();) {
        if ((LONG)(now - g_arrowJobs[i].due) < 0) { ++i; continue; }
        TESForm* f = kLookupFormByID(g_arrowJobs[i].ref);
        if (f && (f->typeID == kFormType_ACHR || f->typeID == kFormType_ACRE) && !(f->flags & TESForm::kFormFlags_Deleted))
            FireArrow(static_cast<TESObjectREFR*>(f), g_arrowJobs[i].yaw, g_arrowJobs[i].pitch);
        g_arrowJobs.erase(g_arrowJobs.begin() + i);
    }
}
static void FireArrow(TESObjectREFR* a, float yawDeg, float pitchDeg) {
    int r;
    __try { r = FireArrowRaw(a, yawDeg, pitchDeg); }
    __except (EXCEPTION_EXECUTE_HANDLER) { r = -4; }
    if (r == 1) LogV("[ARROW] %08X shoots an arrow", a->refID);
    else LogF("[ARROW] %08X could not shoot (%s)", a->refID,
              r == -2 ? "no arrows equipped" : (r == -4 ? "engine error" : "no process"));
}

// ---- v0.20 character sheet on the avatar: attributes (0-7) and skills (12-32), scale.
static const char* const kSheetNames[29] = {
    "Strength", "Intelligence", "Willpower", "Agility", "Speed", "Endurance", "Personality", "Luck",
    "Armorer", "Athletics", "Blade", "Block", "Blunt", "HandToHand", "HeavyArmor", "Alchemy",
    "Alteration", "Conjuration", "Destruction", "Illusion", "Mysticism", "Restoration", "Acrobatics",
    "LightArmor", "Marksman", "Mercantile", "Security", "Sneak", "Speechcraft"};
static int SheetCode(int i) { return i < 8 ? i : 12 + (i - 8); }
static float BaseAV(TESObjectREFR* a, int code) {
    __try { return (float)ThisStdCall(0x005F1910, a, code); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static void ApplyPeerSheet(TESObjectREFR* avatar, const PeerState& peer) {
    if (!peer.hasSheet || peer.sheetVersion == g_avatarSheetVer) return;
    g_avatarSheetVer = peer.sheetVersion;
    if (g_avatarBountySeen >= 0 && peer.bounty != g_avatarBountySeen) {
        TESObjectREFR* player = GetPlayerRef();
        int mine = (int)EvalCondition("GetCrimeGold", player, 0);
        if (mine != peer.bounty) {
            char cmd[48];
            sprintf_s(cmd, "SetCrimeGold %d", peer.bounty < 0 ? 0 : peer.bounty);
            RunOnRef(player, cmd);
            LogF("[CRIME] bounty of player %u is now %d gold: yours too (was %d)", peer.id, peer.bounty, mine);
        }
    }
    g_avatarBountySeen = peer.bounty;
    int changed = 0;
    char cmd[64];
    for (int i = 0; i < 29; ++i) {
        int want = (int)peer.av[i];
        float have = BaseAV(avatar, SheetCode(i));
        if (want < 0 || have < 0 || (int)have == want) continue;
        sprintf_s(cmd, "SetAV %s %d", kSheetNames[i], want);
        RunOnRef(avatar, cmd);
        ++changed;
    }
    if (fabs(avatar->scale - peer.scale) > 0.01f && peer.scale >= 0.5f && peer.scale <= 2.0f) {
        sprintf_s(cmd, "SetScale %.2f", (double)peer.scale);
        RunOnRef(avatar, cmd);
    }
    LogF("[SHEET] avatar %08X: player %u is level %d (%d values updated, scale %.2f, gold %d)",
         avatar->refID, peer.id, peer.level, changed, (double)peer.scale, peer.gold);
}

// Avatar process, checked in Oblivion.exe 1.2.416: the "weapon out" state is the byte at
// process+0x115 (MiddleHighProcess/HighProcess vtable +0x304 GetWeaponOut / +0x308 SetWeaponOut,
// used by the vanilla IsWeaponOut). HighProcess::movementFlags is at +0x1FC.
static const UInt32 kVtbl_HighProcess = 0x00A71814, kVtbl_MiddleHighProcess = 0x00A72684;
static char* ActorProcessRaw(TESObjectREFR* a, bool highOnly) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return nullptr;
    UInt32 vt = *(UInt32*)proc;
    if (vt == kVtbl_HighProcess || (!highOnly && vt == kVtbl_MiddleHighProcess)) return proc;
    return nullptr;
}
static int SetWeaponOutRaw(TESObjectREFR* a, int out) { // out -1 = read only
    char* proc = ActorProcessRaw(a, false);
    if (!proc) return -1;
    if (out >= 0) *(UInt8*)(proc + 0x115) = (UInt8)out;
    return *(UInt8*)(proc + 0x115);
}
static int AvatarWeaponOut(TESObjectREFR* a, int out) {
    if (!a) return -1;
    __try { return SetWeaponOutRaw(a, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static int SetWeaponOutRawSafe(TESObjectREFR* a, int out) { return AvatarWeaponOut(a, out); }

// v0.18 draw/sheathe: the game moves the weapon to the hand (or back) at the animation's
// "attach" key only while the actor's current action is EquipWeapon (0) / UnequipWeapon (1),
// with that animation as the action's sequence (HighProcess currentAction 0x1F4, sequence
// 0x1F8; same pair as vtable +0x2D8 SetCurrentAction). PlayGroup alone only played the motion.
static void ForgetAvatarAnim(UInt32 ref);
// v0.46 mode: 0 = move the weapon without a rebuild, 1 = 3D rebuild, 2 = only start the walk/idle animation again.
struct WeaponJob { UInt32 ref; bool out; DWORD until; int tries; int mode; };
static std::vector<WeaponJob> g_weaponJobs;

static char* FindSequenceRaw(TESObjectREFR* a, UInt8 group) {
    char* proc = ActorProcessRaw(a, false);
    char* animData = proc ? *(char**)(proc + 0x17C) : nullptr;
    for (int i = 0; animData && i < 5; ++i) {
        char* seq = *(char**)(animData + 0xA0 + 4 * i);
        char* grp = seq ? *(char**)(seq + 0x68) : nullptr;
        if (grp && *(UInt8*)(grp + 0x08) == group) return seq;
    }
    return nullptr;
}
static bool SetWeaponActionRaw(TESObjectREFR* a, bool out) {
    char* seq = FindSequenceRaw(a, out ? 17 : 18); // kAnimGroup_Equip / Unequip
    char* proc = ActorProcessRaw(a, true);
    if (!seq || !proc) return false;
    *(SInt16*)(proc + 0x1F4) = out ? 0 : 1;
    *(char**)(proc + 0x1F8) = seq;
    return true;
}
static bool SetWeaponAction(TESObjectREFR* a, bool out) {
    __try { return SetWeaponActionRaw(a, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// v0.19: the engine sometimes replaces the walk animation given with PlayGroup by its own
// (idle), and the actor then slides. Checks that the expected group is still playing.
static int AnimGroupCodeFor(const char* anim) {
    static const struct { const char* anim; int code; } kCodes[] = {
        {"idle", 0}, {"walk", 3}, {"back", 4}, {"left", 5}, {"right", 6},
        {"run", 7}, {"runback", 8}, {"runleft", 9}, {"runright", 10},
    };
    for (auto& c : kCodes) if (strcmp(anim, c.anim) == 0) return c.code;
    return -1;
}
static bool IsGroupPlayingRaw(TESObjectREFR* a, int code) {
    char* proc = ActorProcessRaw(a, false);
    if (!proc) return true; // unknown: do not replay
    UInt64 groups = 0;
    CollectGroupsRaw(*(char**)(proc + 0x17C), groups);
    return groups == 0 || (groups & (1ull << code)) != 0;
}
static bool IsGroupPlaying(TESObjectREFR* a, int code) {
    if (!a || code < 0) return true;
    __try { return IsGroupPlayingRaw(a, code); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

// Starts drawing (out) or sheathing the weapon of an avatar or NPC copy.
// v0.19: the v0.18 animation never showed up in the actor's sequences, so the weapon stayed
// on the belt. Now: play the motion, then at the end set the engine's weapon-out state and
// rebuild the 3D (Update3D): the game places the weapon from that state, as when a save
// with a drawn weapon is loaded.
// v0.28: several Update3D on the same actor within a second crashed the game (queued 3D load with
// a null node, 0x47B87F): at most one rebuild per actor every 1.5 s.
static std::map<UInt32, DWORD> g_lastRebuild;
static std::map<UInt32, DWORD> g_pendingRebuild; // v0.29: ref -> when the postponed rebuild is due
static void SafeUpdate3D(TESObjectREFR* r) {
    if (!r) return;
    DWORD now = GetTickCount();
    DWORD& last = g_lastRebuild[r->refID];
    if (!r->niNode) {
        // v0.34: no 3D yet (just moved into the cell, just enabled): the queued load would read a
        // null node (crash seen on a client right after "MoveTo player"). Again in 1.5 s.
        g_pendingRebuild[r->refID] = now + 1500;
        LogV("[ACTION] %08X: 3D rebuild postponed (no 3D loaded yet)", r->refID);
        return;
    }
    if (last && (DWORD)(now - last) < 1500) {
        // v0.29: postponed, not dropped (a dropped one left the drawn sword invisible).
        g_pendingRebuild[r->refID] = last + 1500;
        LogV("[ACTION] %08X: 3D rebuild postponed (one was done %u ms ago)", r->refID, now - last);
        return;
    }
    last = now;
    static const char kUpdate3D[] = "Update3D";
    RunOnRef(r, kUpdate3D);
}
static void ProcessPendingRebuilds(DWORD now) {
    for (auto it = g_pendingRebuild.begin(); it != g_pendingRebuild.end();) {
        if ((LONG)(now - it->second) < 0) { ++it; continue; }
        UInt32 ref = it->first;
        it = g_pendingRebuild.erase(it);
        TESObjectREFR* r = LookupActor(ref);
        if (r) { SafeUpdate3D(r); LogV("[ACTION] %08X: postponed 3D rebuild done", ref); }
    }
}
// v0.46 draw/sheathe without a rebuild. The engine moves the weapon between its sheath bone and the
// hand with the process function at vtable +0x150 (0x00656270: weaponOut, biped, animData, actor),
// called by its own update at 0x00656D66 with actor vtable +0x168 (biped) and +0x164 (animData); it
// also swaps the animation set (armed / unarmed). Until v0.45 the state byte was written and the whole
// model reloaded by the console Update3D, which showed as a visible "refresh" of the character.
// 1 = done, 2 = the weapon's mesh is on neither bone yet (still loading), below 0 = not possible this way.
static void* NodeChild0(char* node) {
    if (!node || *(UInt16*)(node + 0xB6) == 0) return nullptr;
    void** children = *(void***)(node + 0xB0);
    return children ? children[0] : nullptr;
}
static int MoveWeaponRaw(TESObjectREFR* a, bool out) {
    char* proc = ActorProcessRaw(a, false);
    if (!proc || !a->niNode) return -1;
    UInt32* avt = *(UInt32**)a;
    UInt32* pvt = *(UInt32**)proc;
    void* biped = (void*)ThisStdCall(avt[0x168 / 4], a);
    void* anim = (void*)ThisStdCall(avt[0x164 / 4], a);
    if (!biped || !anim) return -1;
    bool hasWeapon = *(void**)(proc + 0xE4) != nullptr;
    char* hand = nullptr;
    char* sheath = nullptr;
    if (hasWeapon) {
        hand = (char*)ThisStdCall(pvt[0x118 / 4], proc, biped);
        sheath = (char*)ThisStdCall(pvt[0x124 / 4], proc, biped);
        if (!hand || !sheath) return -2; // the engine skips its own call too
        if (*(UInt8*)(proc + 0xF4)) {
            hand = (char*)ThisStdCall(pvt[0x11C / 4], proc, biped);
            if (!hand) return -2;
        }
        if (!NodeChild0(out ? sheath : hand) && !NodeChild0(out ? hand : sheath)) return 2;
    }
    *(UInt8*)(proc + 0x115) = out ? 1 : 0;
    ThisStdCall(pvt[0x150 / 4], proc, (UInt32)(out ? 1 : 0), biped, anim, a);
    if (hasWeapon && !NodeChild0(out ? hand : sheath)) return -3;
    return 1;
}
static int MoveWeapon(TESObjectREFR* a, bool out) {
    if (!a || !g_cfgSmoothWeapon) return -1;
    __try { return MoveWeaponRaw(a, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -9; }
}
static void StartWeaponAnim(TESObjectREFR* r, bool out, DWORD now) {
    if (!r) return;
    RunOnRef(r, out ? "PlayGroup Equip 1" : "PlayGroup Unequip 1");
    // The weapon changes place while the hand is on it; the rebuild of the old method waits for the end.
    DWORD due = now + (g_cfgSmoothWeapon ? 450 : 700);
    for (auto& j : g_weaponJobs) if (j.ref == r->refID) { j.out = out; j.until = due; j.tries = 0; j.mode = 0; return; }
    g_weaponJobs.push_back({r->refID, out, due, 0, 0});
}
static void UpdateWeaponJobs(DWORD now) {
    for (size_t i = 0; i < g_weaponJobs.size();) {
        WeaponJob& j = g_weaponJobs[i];
        if ((LONG)(now - j.until) < 0) { ++i; continue; }
        TESForm* f = kLookupFormByID(j.ref);
        bool keep = false;
        if (f && (f->typeID == kFormType_ACHR || f->typeID == kFormType_ACRE) && !(f->flags & TESForm::kFormFlags_Deleted)) {
            TESObjectREFR* r = static_cast<TESObjectREFR*>(f);
            if (j.mode == 2) {
                ForgetAvatarAnim(r->refID); // walk/idle of the new weapon state
            } else {
                int moved = j.mode == 0 ? MoveWeapon(r, j.out) : -1;
                if (moved == 2 && ++j.tries <= 4) {
                    j.until = now + 250; // the weapon's mesh is still loading
                    keep = true;
                } else if (moved == 1) {
                    LogV("[ACTION] %08X: weapon %s (state %d, moved without a 3D rebuild)", j.ref, j.out ? "in hand" : "put away",
                         AvatarWeaponOut(r, -1));
                    LogEquipState(r, j.out ? "after the draw" : "after the sheathe");
                    j.mode = 2;
                    j.until = now + 400;
                    keep = true;
                } else {
                    AvatarWeaponOut(r, j.out ? 1 : 0);
                    SafeUpdate3D(r);
                    ForgetAvatarAnim(r->refID); // walk/idle again after the rebuild
                    LogV("[ACTION] %08X: weapon %s (state %d, 3D rebuilt, move result %d)", j.ref, j.out ? "in hand" : "put away",
                         AvatarWeaponOut(r, -1), moved);
                    LogEquipState(r, "after the rebuild");
                }
            }
        }
        if (keep) { ++i; continue; }
        g_weaponJobs.erase(g_weaponJobs.begin() + i);
    }
}
// Clears the walk/run/turn bits the engine sets on the avatar when only its angle changes
// (it then played a running animation on the spot). Returns the flags found, -1 if unknown.
static int FixAvatarMoveFlagsRaw(TESObjectREFR* a, bool clear) {
    char* proc = ActorProcessRaw(a, true);
    if (!proc) return -1;
    UInt16* flags = (UInt16*)(proc + 0x1FC);
    int before = *flags;
    if (clear) *flags = (UInt16)(before & ~0x033F); // directions, turns, walk, run
    return before;
}
static int FixAvatarMoveFlags(TESObjectREFR* a, bool clear) {
    if (!a) return -1;
    __try { return FixAvatarMoveFlagsRaw(a, clear); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Oblivion animation group names for PlayGroup.
static const char* AnimGroupFor(const char* anim) {
    static const struct { const char* anim; const char* group; } kGroups[] = {
        {"walk", "Forward"}, {"run", "FastForward"}, {"back", "Backward"}, {"runback", "FastBackward"},
        {"left", "Left"}, {"right", "Right"}, {"runleft", "FastLeft"}, {"runright", "FastRight"},
    };
    for (auto& g : kGroups) if (strcmp(anim, g.anim) == 0) return g.group;
    return "Idle";
}

// The avatar is hidden (engine "Disable") while the other player is somewhere we
// cannot show: another cell, too far, loading screen or disconnected. Otherwise it
// would stay frozen at the door, still playing its last animation.
static bool g_avatarHidden = false;

// A menu that keeps a pointer to an NPC is on top (dialogue, container, training, persuasion...):
// disabling or deleting an actor under it crashes the game on the next frame (seen on the
// client: DialogMenu with the avatar, then "the other player is in another cell" -> Disable).
static bool NpcMenuOpenRaw() {
    if (!kIsMenuMode()) return false;
    switch (kGetTopMenuID()) {
    case kMenu_Container: case kMenu_Dialog: case kMenu_Negotiate: case kMenu_Training: case kMenu_Unk40B:
    case kMenu_SigilStone: case kMenu_Repair: case kMenu_Persuasion: case kMenu_Unk419: case 0x3F4 /* sleep/wait */:
        return true;
    }
    return false;
}
static bool NpcMenuOpen() {
    __try { return NpcMenuOpenRaw(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// v0.24: an actor may be disabled or deleted only when no menu and no subtitle refers to it. The
// HUD subtitle keeps a pointer to the speaker's process (crash in the subtitle update at 0x4536E5
// when the player went to bed while an NPC we had hidden was still "talking").
static bool SafeToDisable(TESObjectREFR* r) {
    if (!r || NpcMenuOpen()) return false;
    return EvalCondition("IsTalking", r, 0) == 0;
}
static std::vector<UInt32> g_pendingDelete; // actors to disable and delete once SafeToDisable
static void DeleteActorLater(UInt32 ref) {
    for (UInt32 r : g_pendingDelete) if (r == ref) return;
    g_pendingDelete.push_back(ref);
}
static void ProcessPendingDeletes() {
    for (size_t i = 0; i < g_pendingDelete.size();) {
        TESObjectREFR* r = LookupActor(g_pendingDelete[i]);
        if (r && !SafeToDisable(r)) { ++i; continue; }
        if (r) { RunOnRef(r, "Disable"); RunOnRef(r, "MarkForDelete"); }
        g_pendingDelete.erase(g_pendingDelete.begin() + i);
    }
}

static void HideAvatar(const char* reason) {
    if (g_avatarHidden) return;
    TESObjectREFR* avatar = ResolveAvatar();
    if (!avatar) return;
    if (!SafeToDisable(avatar)) { LogV("[AVATAR] hide deferred: a menu or a subtitle refers to an NPC"); return; } // retried next tick
    RemoveAvatarHorse("avatar hidden");
    RemoveAvatarIcon();
    RunOnRef(avatar, "Disable");
    g_avatarHidden = true;
    g_avatarAnim[0] = 0; // replay the animation when it comes back
    ResetAvatarActionState();
    LogF("[AVATAR] %08X hidden: %s", g_boundActorRef, reason);
}

static DWORD g_avatarShowTick = 0; // v0.34: last Enable / MoveTo of this avatar
// v0.34: ten EquipItem/UnequipItem calls on an actor that had just been moved into the cell, with no
// 3D loaded yet, crashed the engine's queued 3D load (0x47B87F). The outfit, the face and the 3D
// rebuilds wait until the avatar has its 3D and 1.5 s have passed since it was moved or enabled.
static bool AvatarSettled(TESObjectREFR* avatar, DWORD now) {
    if (!avatar || !avatar->niNode) return false;
    if (g_avatarShowTick && (DWORD)(now - g_avatarShowTick) < 1000) return false;
    if (g_lastMoveToTick && (DWORD)(now - g_lastMoveToTick) < 1000) return false;
    return true;
}
static void ShowAvatar(TESObjectREFR* avatar) {
    if (!g_avatarHidden) return;
    RunOnRef(avatar, "Enable");
    g_avatarShowTick = GetTickCount();
    if (!g_avatarShowTick) g_avatarShowTick = 1;
    g_avatarHidden = false;
    LogF("[AVATAR] %08X visible again", g_boundActorRef);
}

// ---- avatar copies (PlaceAtMe) when the original cannot follow across worldspaces
static UInt32 g_cloneBase = 0;          // base form being spawned, 0 = none pending
static DWORD g_cloneRequestTick = 0;
static int g_moveToStreak = 0;          // MoveTo attempts without the avatar arriving
static std::set<UInt32> g_knownClones;  // copies already adopted (never pick them again)

static TESObjectREFR* FindNewCloneRaw(TESObjectREFR* player, UInt32 baseID) {
    TESObjectCELL* cell = player->parentCell;
    if (!cell) return nullptr;
    for (TESObjectCELL::ObjectListEntry* e = &cell->objectList; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (!r || (r->typeID != kFormType_ACHR && r->typeID != kFormType_ACRE)) continue;
        if ((r->refID >> 24) != 0xFF || r->refID == g_boundActorRef || g_knownClones.count(r->refID)) continue;
        if (r->flags & (TESForm::kFormFlags_Deleted | TESForm::kFormFlags_InitiallyDisabled)) continue;
        if (r->baseForm && r->baseForm->refID == baseID) return r;
    }
    return nullptr;
}
static TESObjectREFR* FindNewClone(TESObjectREFR* player, UInt32 baseID) {
    __try { return FindNewCloneRaw(player, baseID); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static void AdoptClone(TESObjectREFR* clone, const char* cell) {
    UInt32 old = g_boundActorRef;
    TESObjectREFR* oldRef = ResolveAvatar();
    if (oldRef) {
        if ((old >> 24) == 0xFF) {
            // A previous copy: remove it for good.
            RunOnRef(oldRef, "Disable");
            RunOnRef(oldRef, "MarkForDelete");
        } else {
            // The NPC the player picked: give it back its normal life.
            if (g_avatarHidden) RunOnRef(oldRef, "Enable");
            if (g_cfgRestrainAvatar) RunOnRef(oldRef, "SetRestrained 0");
        }
    }
    RemoveAvatarHorse("new avatar");
    RemoveAvatarIcon();
    g_lookAppliedVersion = 0; // a new copy (maybe another base): give it the look again
    g_boundActorRef = clone->refID;
    g_knownClones.insert(clone->refID);
    if (g_cfgRestrainAvatar) RunOnRef(clone, "SetRestrained 1");
    if ((clone->refID >> 24) == 0xFF) RunOnRef(clone, "SetAV Aggression 0"); // never attacks (nor its horse)
    g_cloneBase = 0;
    g_moveToStreak = 0;
    g_needMoveTo = false;
    g_avatarHidden = false;
    g_avatarAnim[0] = 0;
    ResetAvatarActionState();
    g_appliedEquipPeer = 0;      // dress the copy like the other player
    g_appliedEquipVersion = 0;
    g_lastApplyTick = 0;
    LogF("[AVATAR] Now using copy %08X (was %08X) in %s", clone->refID, old, cell);
}

// ---- automatic avatar (v0.15.1): created with PlaceAtMe when the other player is
// connected, removed on disconnect. OLANBind still works and replaces it.
static bool g_avatarAuto = false;     // the bound avatar was created by the plugin
static UInt32 g_spawnBase = 0;        // PlaceAtMe sent for this base, copy not seen yet
static DWORD g_spawnTick = 0;
static bool g_leftoverScanPending = false;

// Full name of an NPC base (TESActorBase::fullName at 0xA0, its string at 0xA4).
static bool SameNpcNameRaw(TESForm* a, TESForm* b) {
    const char* na = *(const char**)((char*)a + 0xA4);
    const char* nb = *(const char**)((char*)b + 0xA4);
    return na && nb && na[0] && strcmp(na, nb) == 0;
}
// v0.47: names our avatar bases were given (SetName, v0.41), kept in the ini. A copy saved in a
// game no longer has the name of the configured base: it is recognised by these names.
static std::vector<std::string> g_avatarNames;
static bool g_avatarNamesLoaded = false;
static void EnsureAvatarNames() {
    if (g_avatarNamesLoaded) return;
    g_avatarNamesLoaded = true;
    char buf[1024] = {};
    GetPrivateProfileStringA("Avatar", "GivenNames", "", buf, sizeof(buf), g_iniPath);
    for (char* q = buf; *q;) {
        char* e = strchr(q, ',');
        if (e) *e = 0;
        if (*q) g_avatarNames.push_back(q);
        if (!e) break;
        q = e + 1;
    }
}
static void RememberAvatarName(const char* name) {
    EnsureAvatarNames();
    for (auto& n : g_avatarNames) if (n == name) return;
    g_avatarNames.push_back(name);
    if (g_avatarNames.size() > 24) g_avatarNames.erase(g_avatarNames.begin());
    std::string all;
    for (auto& n : g_avatarNames) { if (!all.empty()) all += ","; all += n; }
    WritePrivateProfileStringA("Avatar", "GivenNames", all.c_str(), g_iniPath);
}
static bool KnownAvatarNameRaw(TESForm* base) {
    const char* name = *(const char**)((char*)base + 0xA4);
    if (!name || !name[0]) return false;
    for (auto& n : g_avatarNames) if (strcmp(n.c_str(), name) == 0) return true;
    return false;
}
static bool IsAvatarBase(TESObjectREFR* r) {
    UInt32 b = r && r->baseForm ? r->baseForm->refID : 0;
    if (b && (b == g_cfgAvatarMale || b == g_cfgAvatarFemale)) return true;
    // v0.20 copies (FF..., made from Male/Female): same name as the base they come from.
    if (!b || (b >> 24) != 0xFF || r->baseForm->typeID != kFormType_NPC) return false;
    TESForm* m = kLookupFormByID(g_cfgAvatarMale);
    TESForm* f = kLookupFormByID(g_cfgAvatarFemale);
    EnsureAvatarNames();
    __try {
        return (m && SameNpcNameRaw(r->baseForm, m)) || (f && SameNpcNameRaw(r->baseForm, f)) ||
               KnownAvatarNameRaw(r->baseForm);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static UInt32 CloneBase(UInt32 baseId);
static bool g_cloneBaseFailed = false;
static std::vector<UInt32> g_spareBases;   // v0.20: bases of avatars whose player left
static bool NpcIsFemale(UInt32 id) {
    TESForm* f = kLookupFormByID(id);
    if (!f || f->typeID != kFormType_NPC) return false;
    __try { return static_cast<TESNPC*>(f)->actorBaseData.IsFemale(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Base to spawn for this avatar: its own copy when possible, else the configured base.
static UInt32 AvatarBaseFor(bool female, bool create) {
    UInt32 cfg = female ? g_cfgAvatarFemale : g_cfgAvatarMale;
    if (g_avatarCloneBase && (!kLookupFormByID(g_avatarCloneBase) || NpcIsFemale(g_avatarCloneBase) != female))
        g_avatarCloneBase = 0;
    for (size_t i = 0; !g_avatarCloneBase && i < g_spareBases.size(); ++i) {
        if (kLookupFormByID(g_spareBases[i]) && NpcIsFemale(g_spareBases[i]) == female) {
            g_avatarCloneBase = g_spareBases[i];
            g_spareBases.erase(g_spareBases.begin() + i);
        }
    }
    if (!g_avatarCloneBase && create && !g_cloneBaseFailed) {
        g_avatarCloneBase = CloneBase(cfg);
        if (!g_avatarCloneBase) g_cloneBaseFailed = true;
    }
    return g_avatarCloneBase ? g_avatarCloneBase : cfg;
}

static void RemoveAutoAvatar(const char* why) {
    if (!g_avatarAuto) return;
    TESObjectREFR* a = g_boundActorRef ? ResolveAvatar() : nullptr;
    if (a) { RunOnRef(a, "Disable"); RunOnRef(a, "MarkForDelete"); }
    RemoveAvatarHorse(why);
    RemoveAvatarIcon();
    LogF("[AVATAR] Automatic avatar %08X removed (%s)", g_boundActorRef, why);
    ResetAvatarActionState(false);
    g_boundActorRef = 0;
    g_avatarAuto = false;
    g_avatarHidden = false;
    g_spawnBase = 0;
    g_cloneBase = 0;
}

static void MaybeCreateAvatar(DWORD now) {
    g_step = "MaybeCreateAvatar";
    if (!g_cfgAutoAvatar || !g_autoApply) return;
    PeerState peer;
    if (!GetFollowedPeer(peer)) return;
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return;
    bool female = (peer.flags & kFlag_Female) != 0;
    UInt32 want = AvatarBaseFor(female, false);
    if (g_spawnBase) {
        TESObjectREFR* copy = FindNewClone(player, g_spawnBase);
        char cell[16];
        GetCellKey(player, cell);
        if (copy) {
            AdoptClone(copy, cell);
            g_avatarAuto = true;
            g_spawnBase = 0;
            LogF("[AVATAR] Automatic avatar %08X created for player %u (%s)", copy->refID, peer.id,
                 female ? "woman" : "man");
        } else if ((DWORD)(now - g_spawnTick) > 3000) {
            LogF("[AVATAR] PlaceAtMe %08X produced no avatar; retrying in 5 s", g_spawnBase);
            g_spawnBase = 0;
        }
        return;
    }
    if (g_boundActorRef) {
        // Already one. Replace an automatic one only if the other player's sex differs.
        if (!g_avatarAuto || g_cloneBase || g_avatarHidden) return;
        TESObjectREFR* a = ResolveAvatar();
        if (!a || !a->baseForm || a->baseForm->refID == want) return;
    }
    if (g_spawnTick && (DWORD)(now - g_spawnTick) < 5000) return;
    g_spawnTick = now;
    want = AvatarBaseFor(female, true);
    TESForm* base = kLookupFormByID(want);
    if (!base || base->typeID != kFormType_NPC) {
        LogF("[AVATAR] [Avatar] base %08X is not an NPC in this game; set Male=/Female= in OblivionLAN.ini", want);
        return;
    }
    char cmd[48];
    sprintf_s(cmd, "PlaceAtMe %08X 1", want);
    RunOnRef(player, cmd);
    g_spawnBase = want;
    LogF("[AVATAR] Creating the avatar of player %u (%s)", peer.id, cmd);
}

static TESObjectREFR* LookupActor(UInt32 id);
static bool IsAvatarRef(UInt32 ref);
// ---- the avatar on horseback (v0.17)
// A copy of the other player's horse is spawned under the avatar, which mounts it by
// activating it (like an NPC getting on its horse). Then the horse is driven instead of the
// avatar. If the engine refuses the mount, the horse walks next to the avatar.
static UInt32 g_horseRef = 0, g_horseBase = 0;
static UInt32 g_horseSpawnBase = 0;
static void RestoreHorseOwner(TESObjectREFR* horse);
static bool g_horseIsReal = false;         // v0.20: the other player's own horse, not a copy
static int g_horseTries = 0;
static DWORD g_horseSpawnTick = 0, g_horseMountTick = 0, g_horseLeaveTick = 0;
static int g_horseMount = 0;               // 0 none, 1 mounting, 2 mounted, 3 refused
static char g_horseAnim[16] = {};

static TESObjectREFR* ResolveHorse() {
    if (!g_horseRef) return nullptr;
    TESForm* f = kLookupFormByID(g_horseRef);
    if (!f || f->typeID != kFormType_ACRE || (f->flags & TESForm::kFormFlags_Deleted)) return nullptr;
    return static_cast<TESObjectREFR*>(f);
}

static void RemoveAvatarHorse(const char* why) {
    TESObjectREFR* horse = ResolveHorse();
    if (horse) RestoreHorseOwner(horse);
    if (horse && g_horseIsReal) {
        RunOnRef(horse, "SetRestrained 0"); // the real horse stays where it is, with its own AI
        LogF("[HORSE] horse %08X released (%s)", g_horseRef, why);
    } else if (horse) {
        RunOnRef(horse, "Disable");
        RunOnRef(horse, "MarkForDelete");
        LogF("[HORSE] horse %08X removed (%s)", g_horseRef, why);
    }
    g_horseIsReal = false;
    g_horseTries = 0;
    g_horseRef = g_horseBase = g_horseSpawnBase = 0;
    g_horseMount = 0;
    g_horseLeaveTick = 0;
    g_horseAnim[0] = 0;
}

static TESObjectREFR* FindNewRefRaw(TESObjectCELL* cell, UInt32 baseID, UInt8 type) {
    for (TESObjectCELL::ObjectListEntry* e = cell ? &cell->objectList : nullptr; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (!r || r->typeID != type || (r->refID >> 24) != 0xFF || g_knownClones.count(r->refID)) continue;
        if (r->flags & (TESForm::kFormFlags_Deleted | TESForm::kFormFlags_InitiallyDisabled)) continue;
        if (r->baseForm && r->baseForm->refID == baseID && !HorseOrRiderRaw(r)) return r;
    }
    return nullptr;
}
static TESObjectREFR* FindNewRef(TESObjectCELL* cell, UInt32 baseID, UInt8 type) {
    __try { return FindNewRefRaw(cell, baseID, type); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// v0.20 mounting through the engine (Oblivion.exe 1.2.416, found by disassembly):
//  TryMountHorse(horse, rider) 0x646400 (cdecl): checks horse alive, free, ridable, owned by or free
//  for the rider, then Character::MountHorse 0x612240 (thiscall) which links rider and horse (+0xD4)
//  and gives the rider the MOUNT_HORSE procedure (walk up, climb, sit). Dismount:
//  Character::SetPackageDismount 0x611D70. Seated when HighProcess sitSleepState (+0x11D) >= 3.
//  The console "Activate" went through TESCreature::Activate, which makes an aggressive NPC attack
//  the horse instead, and the mount is aborted if the NPC rider may not use the horse: the horse is
//  therefore owned by the avatar's base NPC while it rides (ownership restored afterwards).
static UInt32 g_horseOrigOwner = 0;
static bool g_horseOwnerChanged = false;
typedef bool (__cdecl* _TryMountHorse)(TESObjectREFR* horse, TESObjectREFR* rider);

// Both actors must be fully loaded: a process, a 3D node, the same cell; the horse must be a
// horse creature (TESCreature creatureType at +0x104 == 4) and alive.
static int MountPreconditionsRaw(TESObjectREFR* avatar, TESObjectREFR* horse) {
    if (HorseOrRiderRaw(avatar) || HorseOrRiderRaw(horse)) return 1;
    if (!*(void**)((char*)avatar + 0x58) || !*(void**)((char*)horse + 0x58)) return 2;
    if (!avatar->niNode || !horse->niNode) return 3;
    if (!avatar->parentCell || avatar->parentCell != horse->parentCell) return 4;
    if (!horse->baseForm || horse->baseForm->typeID != kFormType_Creature || *(UInt8*)((char*)horse->baseForm + 0x104) != 4) return 5;
    if (avatar->typeID != kFormType_ACHR) return 6;
    return 0;
}
static int MountPreconditions(TESObjectREFR* avatar, TESObjectREFR* horse) {
    __try { return MountPreconditionsRaw(avatar, horse); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 7; }
}
static bool EngineMountRaw(TESObjectREFR* avatar, TESObjectREFR* horse) {
    bool ok = ((_TryMountHorse)0x00646400)(horse, avatar);
    return ok && HorseOrRiderRaw(avatar) == horse;
}
static bool EngineMount(TESObjectREFR* avatar, TESObjectREFR* horse) {
    __try { return EngineMountRaw(avatar, horse); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void EngineDismount(TESObjectREFR* avatar) {
    __try { if (HorseOrRiderRaw(avatar)) ThisStdCall(0x00611D70, avatar); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static int SitSleepState(TESObjectREFR* a) {
    __try {
        char* proc = *(char**)((char*)a + 0x58);
        return proc ? *(UInt8*)(proc + 0x11D) : -1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
// ---- v0.23 sitting and sleeping (chairs, benches, beds)
// HighProcess keeps sitSleepState (+0x11D: 3 sitting down, 4 seated, 5 getting up, 8 lying down,
// 9 asleep, 10 getting up), the furniture reference (+0x120) and the marker in use (+0x124)
// (xOBSE GameProcess.h). The avatar is seated by the engine itself: BaseProcess::SetSleepState
// (virtual +0x370 = 0x654D00 in 1.2.416: checks actor != player and its anim data, hides body parts for
// states 3-5, then writes +0x11D/+0x120/+0x124; +0x378 is only GetFurniture, called by mistake until v0.29)
// with state 3 (8 for a bed) on the same furniture and marker; the engine then
// plays the sit-down animation and moves it onto the marker. Standing up: state 5 (10).
static int g_avatarSit = 0;          // 0 standing, 1 asked to sit, 2 seated
static DWORD g_avatarSitTick = 0;
static UInt32 g_avatarSitFurn = 0;
static int g_avatarSitTries = 0;     // v0.28: alternate the two ways of seating it
static bool ReadLocalSitRaw(TESObjectREFR* a, int* state, UInt32* furn, int* marker) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return false;
    UInt32 vt = *(UInt32*)proc;
    if (vt != kVtbl_HighProcess && vt != kVtbl_MiddleHighProcess) return false;
    *state = *(UInt8*)(proc + 0x11D);
    TESObjectREFR* f = *(TESObjectREFR**)(proc + 0x120);
    *furn = f ? f->refID : 0;
    *marker = *(UInt8*)(proc + 0x124);
    return true;
}
static bool ReadLocalSit(TESObjectREFR* a, int* state, UInt32* furn, int* marker) {
    __try { return ReadLocalSitRaw(a, state, furn, marker); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool EngineSetSleepStateRaw(TESObjectREFR* a, int state, TESObjectREFR* furn, int marker) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return false;
    UInt32 vt = *(UInt32*)proc;
    if (vt != kVtbl_HighProcess && vt != kVtbl_MiddleHighProcess) return false;
    if (!ThisStdCall((*(UInt32**)a)[0x164 / 4], a)) return false; // no 3D here
    ThisStdCall((*(UInt32**)proc)[0x370 / 4], proc, a, (UInt32)state, furn, (UInt32)marker);
    return true;
}
static bool EngineSetSleepState(TESObjectREFR* a, int state, TESObjectREFR* furn, int marker) {
    __try { return EngineSetSleepStateRaw(a, state, furn, marker); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SeatedState(int st) { return st >= 3 && st <= 10 && st != 5 && st != 10; }
// True while the avatar is seated or getting seated / up: no MoveRef and no walk animation then.
static bool UpdateAvatarSit(TESObjectREFR* avatar, const PeerState& peer, DWORD now) {
    int cur = SitSleepState(avatar);
    if (peer.furniture && !g_avatarDown) {
        if (SeatedState(cur)) { g_avatarSit = 2; return true; }
        if (cur == 5 || cur == 10) return true;                 // still getting up from the last one
        // v0.28: while a sit is pending, no SetPos and no animation for 3 s (they cancelled the sit-down).
        if (g_avatarSit == 1 && (DWORD)(now - g_avatarSitTick) < 3000) return true;
        if ((DWORD)(now - g_avatarSitTick) < 3000) return false; // one try every 3 s
        TESObjectREFR* furn = LookupRef(peer.furniture);
        if (!furn || !furn->niNode) { g_avatarSitTick = now; LogV("[SIT] furniture %08X of player %u is not loaded here", peer.furniture, peer.id); return false; }
        if (g_avatarSit == 1) LogF("[SIT] avatar %08X: state %d after 3 s (try %d did not seat it)", g_boundActorRef, cur, g_avatarSitTries);
        g_avatarSitTick = now;
        ++g_avatarSitTries;
        int state = peer.sitState >= 8 ? 8 : 3;
        bool ok;
        const char* how;
        int method = g_avatarSitTries % 3; // v0.29: 1 restrained + SetSleepState, 2 freed + SetSleepState, 0 freed + Activate
        if (method != 1 && g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 0");
        if (method == 1 || method == 2) {
            // The engine call the AI uses once it has reached the furniture.
            ok = EngineSetSleepState(avatar, state, furn, peer.furMarker);
            how = ok ? (method == 1 ? "SetSleepState while restrained" : "SetSleepState, freed") : "SetSleepState refused";
        } else {
            // Activating the furniture as the actor (what an NPC does to sit).
            char cmd[48];
            sprintf_s(cmd, "Activate %08X 1", avatar->refID);
            RunOnRef(furn, cmd);
            ok = true;
            how = "furniture activated, freed";
        }
        if (method != 1) {
            g_avatarFreeUntil = now + 3000;
            if (!g_avatarFreeUntil) g_avatarFreeUntil = 1;
        }
        g_avatarSit = ok ? 1 : 0;
        g_avatarSitFurn = peer.furniture;
        g_avatarAnim[0] = 0;
        LogF("[SIT] avatar %08X %s on %08X (marker %d) like player %u: %s", g_boundActorRef,
             state == 8 ? "lies down" : "sits down", peer.furniture, peer.furMarker, peer.id, how);
        return ok;
    }
    if (SeatedState(cur)) {
        if ((DWORD)(now - g_avatarSitTick) >= 1500) {
            g_avatarSitTick = now;
            int st = 0, marker = 0x7F;
            UInt32 fr = 0;
            ReadLocalSit(avatar, &st, &fr, &marker);
            TESObjectREFR* furn = LookupRef(fr ? fr : g_avatarSitFurn);
            if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 0");
            bool ok = EngineSetSleepState(avatar, cur >= 8 ? 10 : 5, furn, marker);
            g_avatarFreeUntil = now + 2500;
            if (!g_avatarFreeUntil) g_avatarFreeUntil = 1;
            LogF("[SIT] avatar %08X gets up (%s)", g_boundActorRef, ok ? "engine ok" : "refused");
        }
        return true;
    }
    if (cur == 5 || cur == 10) return true; // getting up: let the animation finish
    if (g_avatarSit) { g_avatarSit = 0; g_avatarSitFurn = 0; g_avatarAnim[0] = 0; }
    g_avatarSitTries = 0;
    return false;
}

// ---- v0.25 icon above the avatar while its player talks or trades with an NPC
// A vanilla static (crystal ball / coin bundle by default, [Icons] in the ini) is placed with
// PlaceAtMe, scaled, and kept 145 units above the avatar's head, turning slowly.
static UInt32 g_avatarIconRef = 0;   // the placed static (0 = none)
static int g_avatarIconKind = 0;     // 0 none, 1 talk, 2 trade, 3 player marker (v0.38)
static DWORD g_avatarIconTick = 0;   // when PlaceAtMe was sent (waiting for the new reference)
static int IconKindForMenu(int menu) {
    switch (menu) {
    case kMenu_Dialog: case kMenu_Persuasion: return 1;
    case kMenu_Negotiate: case kMenu_Training: case 0x405 /* recharge */: case kMenu_Repair: case kMenu_Container: return 2;
    }
    return 0;
}
static TESObjectREFR* FindNewIconRaw(TESObjectCELL* cell, UInt32 base) {
    for (TESObjectCELL::ObjectListEntry* e = cell ? &cell->objectList : nullptr; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (!r || r->typeID != kFormType_REFR || (r->refID >> 24) != 0xFF || g_knownClones.count(r->refID)) continue;
        if (r->flags & TESForm::kFormFlags_Deleted) continue;
        if (r->baseForm && r->baseForm->refID == base) return r;
    }
    return nullptr;
}
static TESObjectREFR* FindNewIcon(TESObjectCELL* cell, UInt32 base) {
    __try { return FindNewIconRaw(cell, base); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static void RemoveAvatarIcon() {
    if (g_avatarIconRef) {
        TESObjectREFR* r = LookupRef(g_avatarIconRef);
        if (r) { RunOnRef(r, "Disable"); RunOnRef(r, "MarkForDelete"); }
    }
    g_avatarIconRef = 0;
    g_avatarIconKind = 0;
    g_avatarIconTick = 0;
}
static UInt32 IconBase(int kind) { return kind == 1 ? g_cfgIconTalk : kind == 2 ? g_cfgIconTrade : kind == 3 ? g_cfgIconPlayer : 0; }
static float IconScale(int kind) { return kind == 2 ? g_cfgIconTradeScale : kind == 3 ? g_cfgIconPlayerScale : g_cfgIconScale; }
static void UpdateAvatarIcon(TESObjectREFR* avatar, const PeerState& peer, DWORD now) {
    int want = g_avatarDown ? 0 : IconKindForMenu(peer.menu);
    if (!want && !g_avatarDown && g_cfgIconPlayer && (!g_cfgHudMarker || g_hudMarkerState < 0))
        want = 3; // v0.38: the 3D player marker, whenever nothing else is shown (v0.40: only without the HUD badge)
    UInt32 base = IconBase(want);
    if (want != g_avatarIconKind) {
        RemoveAvatarIcon();
        if (!base) return;
        char cmd[48];
        sprintf_s(cmd, "PlaceAtMe %08X 1", base);
        RunOnRef(avatar, cmd);
        g_avatarIconKind = want;
        g_avatarIconTick = now;
        return;
    }
    if (!want) return;
    TESObjectREFR* icon = g_avatarIconRef ? LookupRef(g_avatarIconRef) : nullptr;
    if (!icon) {
        if (g_avatarIconRef) { g_avatarIconRef = 0; g_avatarIconKind = 0; return; } // gone with its cell: again next tick
        icon = FindNewIcon(avatar->parentCell, base);
        if (!icon) { if ((DWORD)(now - g_avatarIconTick) > 3000) g_avatarIconKind = 0; return; } // not spawned: retry
        g_avatarIconRef = icon->refID;
        g_knownClones.insert(icon->refID);
        char cmd[48];
        sprintf_s(cmd, "SetScale %.2f", (double)IconScale(g_avatarIconKind));
        RunOnRef(icon, cmd);
        LogF("[ICON] %08X above avatar %08X: player %u %s", icon->refID, g_boundActorRef, peer.id,
             g_avatarIconKind == 1 ? "is talking to an NPC" : g_avatarIconKind == 2 ? "is trading" : "marked (player marker)");
    }
    float* p = avatar->GetPos();
    if (p) MoveRef(icon, p[0], p[1], p[2] + 145.0f, (float)(now % 3600) / 10.0f); // one turn every 3.6 s
}

static UInt32 OwnerOf(TESObjectREFR* r) {
    __try {
        for (BSExtraData* x = r->baseExtraList.m_data; x; x = x->next)
            if (x->type == kExtraData_Ownership) {
                TESForm* o = static_cast<ExtraOwnership*>(x)->owner;
                return o ? o->refID : 0;
            }
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static void GiveHorseToAvatar(TESObjectREFR* horse, TESObjectREFR* avatar) {
    if (!avatar->baseForm) return;
    g_horseOrigOwner = OwnerOf(horse);
    g_horseOwnerChanged = true;
    LogV("[HORSE] step: horse %08X owner %08X -> avatar base %08X", horse->refID, g_horseOrigOwner, avatar->baseForm->refID);
    char cmd[48];
    sprintf_s(cmd, "SetOwnership %08X", avatar->baseForm->refID);
    RunOnRef(horse, cmd);
}
static void RestoreHorseOwner(TESObjectREFR* horse) {
    if (!g_horseOwnerChanged || !horse) { g_horseOwnerChanged = false; return; }
    g_horseOwnerChanged = false;
    if (g_horseOrigOwner) {
        char cmd[48];
        sprintf_s(cmd, "SetOwnership %08X", g_horseOrigOwner);
        RunOnRef(horse, cmd);
    } else RunOnRef(horse, "ClearOwnership");
    g_horseOrigOwner = 0;
}

// Starts the mount; true if the engine accepted (the avatar then walks up and climbs by itself).
static bool StartMount(TESObjectREFR* avatar, TESObjectREFR* horse, DWORD now, const char* how) {
    g_step = "horse mount call";
    int pre = MountPreconditions(avatar, horse);
    if (pre) {
        ++g_horseTries;
        g_horseMountTick = now;
        LogF("[HORSE] %s: not ready for avatar %08X on horse %08X (check %d: 1 already linked, 2 no process, 3 no 3D, "
             "4 not the same cell, 5 not a horse, 6 not an NPC)", how, avatar->refID, horse->refID, pre);
        return false;
    }
    if (EvalCondition("GetDead", horse, 0) != 0) { g_horseTries = 3; LogF("[HORSE] horse %08X is dead here", horse->refID); return false; }
    if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 0"); // the mount procedure needs its AI
    LogF("[HORSE] %s: calling the engine for avatar %08X on horse %08X", how, avatar->refID, horse->refID);
    bool ok = EngineMount(avatar, horse);
    g_horseMount = ok ? 1 : 0;
    g_horseMountTick = now;
    ++g_horseTries;
    LogF("[HORSE] %s: avatar %08X %s horse %08X (try %d, sit state %d)", how, avatar->refID,
         ok ? "starts getting on" : "was refused by the engine for", horse->refID, g_horseTries, SitSleepState(avatar));
    return ok;
}

// Returns true while the horse carries the avatar (the avatar must then not be moved).
static bool UpdateAvatarHorse(TESObjectREFR* avatar, const PeerState& peer, float x, float y, float z,
                              float yaw, DWORD now) {
    TESObjectREFR* horse = ResolveHorse();
    char cmd[64];
    if (g_horseRef && !horse) RemoveAvatarHorse("horse lost");
    if (horse && peer.horse != g_horseBase) {
        // The other player got off (or changed horse): get off, then release/remove the horse.
        if (!g_horseLeaveTick) {
            g_horseLeaveTick = now;
            if (HorseOrRider(avatar) == horse) {
                EngineDismount(avatar);
                g_horseMount = 4;
                LogF("[HORSE] avatar %08X gets off horse %08X", avatar->refID, g_horseRef);
            }
        }
        if (g_horseMount == 4 && HorseOrRider(avatar) == horse && (DWORD)(now - g_horseLeaveTick) < 4000) return true;
        bool stillOn = HorseOrRider(avatar) == horse;
        if (stillOn) { // the engine did not let go: unlink by hand (SetMountedHorse / SetRider)
            __try { ThisStdCall(0x00611EB0, avatar, (void*)nullptr); ThisStdCall(0x00625010, horse, (void*)nullptr); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        RestoreHorseOwner(horse);
        RemoveAvatarHorse(stillOn ? "the other player got off; the avatar was unlinked by hand" : "the other player got off");
        if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 1");
        g_avatarAnim[0] = 0;
        return false;
    }
    if (!peer.horse || g_cfgHorseMode == 0) return false;
    static DWORD s_firstSeen = 0;
    if (!horse && !g_horseSpawnBase) {
        if ((DWORD)(now - s_firstSeen) > 10000) LogF("[HORSE] step: player %u rides horse base %08X (ref %08X): looking for one here",
                                                      peer.id, peer.horse, peer.horseRef);
        s_firstSeen = now;
    }
    if (!horse && peer.horseRef && !g_horseSpawnBase) {
        // The same horse exists here (stable, owned): bring it to the avatar instead of a copy.
        TESObjectREFR* real = LookupActor(peer.horseRef);
        char realCell[16] = "", myCell[16] = "";
        bool loaded = real && real->niNode && real->parentCell;
        if (loaded) { GetCellKey(real, realCell); GetCellKey(avatar, myCell); }
        if (loaded && real->baseForm && real->baseForm->refID == peer.horse && strcmp(realCell, myCell) == 0 &&
            realCell[0] != 'u' && !HorseOrRider(real) && !IsAvatarRef(real->refID) &&
            EvalCondition("GetDead", real, 0) == 0) {
            g_horseRef = real->refID;
            g_horseBase = peer.horse;
            g_horseIsReal = true;
            g_horseTries = 0;
            LogF("[HORSE] step: the other player's horse %08X is loaded here; moving it to the avatar", real->refID);
            sprintf_s(cmd, "MoveTo %08X", avatar->refID);
            RunOnRef(real, cmd);
            GiveHorseToAvatar(real, avatar);
            g_horseMountTick = now; // the mount starts on the next tick, once MoveTo is done
            g_horseMount = 0;
            LogF("[HORSE] the other player's horse %08X exists here: brought to avatar %08X", g_horseRef, avatar->refID);
            return true;
        }
    }
    if (!horse) {
        if (g_horseSpawnBase) {
            TESObjectREFR* found = FindNewRef(avatar->parentCell, g_horseSpawnBase, kFormType_ACRE);
            if (!found) {
                if ((DWORD)(now - g_horseSpawnTick) > 3000) {
                    LogF("[HORSE] PlaceAtMe %08X produced no horse; retrying", g_horseSpawnBase);
                    g_horseSpawnBase = 0;
                }
                return false;
            }
            g_knownClones.insert(found->refID);
            g_horseRef = found->refID;
            g_horseBase = g_horseSpawnBase;
            g_horseSpawnBase = 0;
            g_horseIsReal = false;
            g_horseTries = 0;
            GiveHorseToAvatar(found, avatar);
            g_horseMountTick = now;
            g_horseMount = 0;
            LogF("[HORSE] horse %08X (base %08X) spawned for avatar %08X", g_horseRef, g_horseBase, avatar->refID);
            return true;
        }
        if (g_horseSpawnTick && (DWORD)(now - g_horseSpawnTick) < 5000) return false;
        g_horseSpawnTick = now;
        TESForm* base = kLookupFormByID(peer.horse);
        if (!base || base->typeID != kFormType_Creature) {
            LogF("[HORSE] horse base %08X unknown here (different mods?)", peer.horse);
            return false;
        }
        LogF("[HORSE] step: spawning a copy of horse %08X at the avatar", peer.horse);
        sprintf_s(cmd, "PlaceAtMe %08X 1", peer.horse);
        RunOnRef(avatar, cmd);
        g_horseSpawnBase = peer.horse;
        return false;
    }
    if (g_horseMount == 0) {
        // Horse here, avatar not on it yet: ask the engine (up to 3 times, 1.5 s apart).
        if (g_horseTries >= 3 || g_cfgHorseMode == 2) {
            g_horseMount = 3;
            if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 1");
            LogF("[HORSE] avatar %08X could not get on horse %08X: the horse will walk next to it", avatar->refID, g_horseRef);
        } else if ((DWORD)(now - g_horseMountTick) >= (g_horseTries ? 1500u : 200u)) {
            if (g_horseTries) {
                float* hp = horse->GetPos();
                MoveRef(avatar, hp[0] - sinf(horse->rotZ) * 70.0f, hp[1] - cosf(horse->rotZ) * 70.0f, hp[2], yaw);
            }
            StartMount(avatar, horse, now, g_horseTries ? "retry" : "mount");
        }
        if (g_horseMount != 3) return true;
    }
    if (g_horseMount == 1) {
        bool linked = HorseOrRider(avatar) == horse;
        int sit = SitSleepState(avatar);
        if (linked && sit >= 3) {
            g_horseMount = 2;
            g_avatarAnim[0] = 0;
            LogF("[HORSE] avatar %08X is seated on horse %08X", avatar->refID, g_horseRef);
        } else if (!linked) {
            // The engine aborted the mount (ownership, package): try again.
            g_horseMount = 0;
            g_horseMountTick = now;
            LogF("[HORSE] avatar %08X: the mount was cancelled by the engine (sit state %d)", avatar->refID, sit);
        } else if ((DWORD)(now - g_horseMountTick) > 10000) {
            LogF("[HORSE] avatar %08X: still not seated after 10 s (sit state %d); driving the horse anyway", avatar->refID, sit);
            g_horseMount = 2;
        }
        if (g_horseMount != 2) return true; // mounting: the horse must stay still and keep its AI
    }
    // Drive the horse (next to the avatar if it could not get on).
    float hx = x, hy = y;
    if (g_horseMount == 3) {
        double r = yaw / 57.29577951308232;
        hx += (float)(cos(r) * 110.0);
        hy -= (float)(sin(r) * 110.0);
    }
    MoveRef(horse, hx, hy, z, yaw);
    if (strcmp(peer.anim, g_horseAnim) != 0) {
        strcpy_s(g_horseAnim, peer.anim);
        sprintf_s(cmd, "PlayGroup %s 1", AnimGroupFor(peer.anim));
        RunOnRef(horse, cmd);
    }
    return g_horseMount == 2 || g_horseMount == 4;
}

// ---- appearance of the player character (v0.17)
// TESNPC (SDK): race.race at 0xE8, FaceGen lists unk1[0..2] at 0x108/0x120/0x138
// ({count, stride, ?, float* begin, end, capacity}, as written by the game's NPC save code
// at 0x5258xx: FGGS, FGGA, FGTS), hair 0x1C8, hairLength 0x1CC, eyes 0x1D0, cached heads
// face0/face1 0x1D4/0x1D8, hairColorRGB 0x1E8.
static TESForm* AsForm(void* p) { return reinterpret_cast<TESForm*>(p); }

static bool ReadLookRaw(TESObjectREFR* player, PlayerLook& L) {
    TESNPC* npc = static_cast<TESNPC*>(player->baseForm);
    if (!npc) return false;
    L.race = npc->race.race ? AsForm(npc->race.race)->refID : 0;
    L.hair = npc->hair ? AsForm(npc->hair)->refID : 0;
    L.eyes = npc->eyes ? AsForm(npc->eyes)->refID : 0;
    L.hairLength = npc->hairLength;
    memcpy(&L.hairColor, npc->hairColorRGB, 4);
    const char* path = npc->model.GetModelPath();
    size_t n = 0;
    for (; path && path[n] && n < sizeof(L.skeleton) - 1; ++n) {
        char c = path[n] == '\\' ? '/' : path[n]; // no JSON escaping needed
        if (!isalnum((unsigned char)c) && !strchr("/_. -", c)) return false;
        L.skeleton[n] = c;
    }
    L.skeleton[n] = 0;
    for (int k = 0; k < 3; ++k) {
        TESNPC::Unk& u = npc->unk1[k];
        float* values = (float*)u.unk3;
        if (u.unk0 != (UInt32)kFaceCounts[k] || !values) return false;
        for (int i = 0; i < kFaceCounts[k]; ++i) L.face[k][i] = values[u.unk1 * i];
    }
    return true;
}
static bool ReadLook(TESObjectREFR* player, PlayerLook& L) {
    __try { return ReadLookRaw(player, L); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static DWORD g_lookCheckTick = 0;
static UInt32 g_lookSentHash = 0;
static bool SendLookIfNeeded(DWORD now) {
    if ((DWORD)(now - g_lookCheckTick) < 3000) return true;
    g_lookCheckTick = now;
    PlayerLook L = {};
    if (!ReadLook(GetPlayerRef(), L)) {
        static bool s_warned = false;
        if (!s_warned) { s_warned = true; WriteLog("[LOOK] could not read your character's appearance"); }
        return true;
    }
    UInt32 hash = 2166136261u; // FNV-1a over the look
    const UInt8* bytes = reinterpret_cast<const UInt8*>(&L);
    for (size_t i = 0; i < offsetof(PlayerLook, version); ++i) hash = (hash ^ bytes[i]) * 16777619u;
    if (!InterlockedExchange(&g_lookDirty, 0) && hash == g_lookSentHash) return true;
    g_lookSentHash = hash;
    std::string msg;
    char buf[400]; // the skeleton path alone may be 127 characters
    sprintf_s(buf, "{\"type\":\"look\",\"race\":\"%08X\",\"hair\":\"%08X\",\"eyes\":\"%08X\",\"hlen\":%u,\"hcol\":%u,\"skel\":\"%s\"",
              L.race, L.hair, L.eyes, L.hairLength, L.hairColor, L.skeleton);
    msg = buf;
    static const char* const kKeys[3] = {"fggs", "fgga", "fgts"};
    for (int k = 0; k < 3; ++k) {
        msg += ",\"";
        msg += kKeys[k];
        msg += "\":[";
        for (int i = 0; i < kFaceCounts[k]; ++i) {
            sprintf_s(buf, "%s%.4f", i ? "," : "", std::isfinite(L.face[k][i]) ? (double)L.face[k][i] : 0.0);
            msg += buf;
        }
        msg += "]";
    }
    msg += "}\n";
    LogF("[LOOK] your appearance sent (race %08X, %u bytes)", L.race, (unsigned)msg.size());
    return SendLine(msg.c_str());
}

static bool ApplyLookRaw(TESObjectREFR* avatar, const PlayerLook& L, TESForm* race, TESForm* hair, TESForm* eyes,
                         const char* skeleton, bool& skeletonChanged) {
    TESNPC* npc = static_cast<TESNPC*>(avatar->baseForm);
    if (!npc || AsForm(npc)->typeID != kFormType_NPC) return false;
    if (race) npc->race.race = reinterpret_cast<TESRace*>(race);
    if (hair) { npc->hair = reinterpret_cast<TESHair*>(hair); npc->hairLength = L.hairLength; }
    if (eyes) npc->eyes = reinterpret_cast<TESEyes*>(eyes);
    memcpy(npc->hairColorRGB, &L.hairColor, 4);
    // v0.20: a copy of the Male/Female base may still point at the original's face arrays
    // (shallow copy): give it its own, or two avatars would share one face.
    TESNPC* originals[2] = {nullptr, nullptr};
    TESForm* om = kLookupFormByID(g_cfgAvatarMale);
    TESForm* of = kLookupFormByID(g_cfgAvatarFemale);
    if (om && om->typeID == kFormType_NPC && om != AsForm(npc)) originals[0] = static_cast<TESNPC*>(om);
    if (of && of->typeID == kFormType_NPC && of != AsForm(npc)) originals[1] = static_cast<TESNPC*>(of);
    for (int k = 0; k < 3; ++k) {
        TESNPC::Unk& u = npc->unk1[k];
        bool shared = false;
        for (TESNPC* o : originals) if (o && o->unk1[k].unk3 == u.unk3) shared = true;
        UInt32 bytes = u.unk4 > u.unk3 ? u.unk4 - u.unk3 : u.unk0 * u.unk1 * 4;
        if (shared && u.unk3 && bytes && bytes <= 4096) {
            char* fresh = (char*)kFormHeapAlloc(bytes);
            if (fresh) {
                memcpy(fresh, (void*)u.unk3, bytes);
                u.unk3 = (UInt32)fresh;
                u.unk4 = u.unk5 = (UInt32)(fresh + bytes);
            }
        }
    }
    for (int k = 0; k < 3; ++k) {
        TESNPC::Unk& u = npc->unk1[k];
        float* values = (float*)u.unk3;
        if (u.unk0 != (UInt32)kFaceCounts[k] || !values) continue;
        for (int i = 0; i < kFaceCounts[k]; ++i) values[u.unk1 * i] = L.face[k][i];
    }
    npc->face0 = nullptr; // cached heads: built again from the new face data
    npc->face1 = nullptr;
    const char* cur = npc->model.GetModelPath();
    skeletonChanged = skeleton[0] && (!cur || _stricmp(cur, skeleton) != 0);
    if (skeletonChanged) npc->model.SetModelPath(skeleton);
    return true;
}

static void ApplyPeerLook(TESObjectREFR* avatar, UInt32 peerId) {
    PlayerLook L;
    EnterCriticalSection(&g_lock);
    auto it = g_peerLooks.find(peerId);
    bool have = it != g_peerLooks.end();
    if (have) L = it->second;
    LeaveCriticalSection(&g_lock);
    if (!have || (g_lookAppliedPeer == peerId && g_lookAppliedVersion == L.version)) return;
    g_lookAppliedPeer = peerId;
    g_lookAppliedVersion = L.version;
    TESForm* race = kLookupFormByID(L.race);
    TESForm* hair = kLookupFormByID(L.hair);
    TESForm* eyes = kLookupFormByID(L.eyes);
    if (race && race->typeID != kFormType_Race) race = nullptr;
    if (hair && hair->typeID != kFormType_Hair) hair = nullptr;
    if (eyes && eyes->typeID != kFormType_Eyes) eyes = nullptr;
    char skeleton[128];
    strcpy_s(skeleton, L.skeleton);
    for (char* c = skeleton; *c; ++c) if (*c == '/') *c = '\\';
    bool skeletonChanged = false, ok;
    __try { ok = ApplyLookRaw(avatar, L, race, hair, eyes, skeleton, skeletonChanged); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) { LogF("[LOOK] could not change avatar %08X", g_boundActorRef); return; }
    SafeUpdate3D(avatar);
    g_appliedEquipVersion = 0; // dress it again after the new 3D
    g_avatarAnim[0] = 0;
    LogF("[LOOK] avatar %08X now looks like player %u (race %s, hair %s, eyes %s%s)", g_boundActorRef, peerId,
         race ? "ok" : "unknown", hair ? "ok" : "unknown", eyes ? "ok" : "unknown",
         skeletonChanged ? ", new skeleton" : "");
}

// Moves the bound avatar to the followed peer. Returns true if commands were issued.
static bool ApplyRemote(bool verbose) {
    if (!g_boundActorRef) { if (verbose) WriteLog("[AVATAR] No avatar bound (select an NPC, then OLANBind)"); return false; }
    PeerState peer;
    if (!GetFollowedPeer(peer)) {
        LogSkip("no fresh remote position");
        HideAvatar("no news from the other player (loading screen or disconnected)");
        return false;
    }
    TESObjectREFR* player = GetPlayerRef();
    float* local = player ? player->GetPos() : nullptr;
    if (!local) return false;

    char localCell[16];
    GetCellKey(player, localCell);
    bool remoteKnown = strcmp(peer.cell, "unknown") != 0;
    if (remoteKnown && strcmp(peer.cell, localCell) != 0) {
        char why[96];
        sprintf_s(why, "remote in %s, you are in %s", peer.cell, localCell);
        LogSkip(why);
        HideAvatar("the other player is in another cell");
        return false;
    }
    double dx = (double)peer.x - local[0], dy = (double)peer.y - local[1], dz = (double)peer.z - local[2];
    if (dx * dx + dy * dy + dz * dz > (double)g_cfgMaxDistance * g_cfgMaxDistance) {
        LogSkip("remote farther than MaxDistance from you");
        HideAvatar("the other player is farther than MaxDistance");
        return false;
    }

    TESObjectREFR* avatar = ResolveAvatar();
    if (!avatar) {
        if (g_avatarAuto) {
            // The game deleted our copy with its cell (fast travel, door): make a new one here.
            LogF("[AVATAR] automatic avatar %08X no longer exists (its area was unloaded); creating a new one",
                 g_boundActorRef);
            RemoveAvatarHorse("avatar lost");
            ResetAvatarActionState(false);
            g_boundActorRef = 0;
            g_avatarAuto = false;
            g_avatarHidden = false;
            g_cloneBase = 0;
            g_spawnBase = 0;
            g_spawnTick = 0;
            return false;
        }
        LogSkip("avatar NPC not found (deleted? OLANBind again)");
        return false;
    }
    ShowAvatar(avatar);

    // The avatar must be in the player's cell. Its own AI can walk it back out
    // through a door, so check where it really is on every tick, not only when
    // the local player changes cell.
    char avatarCell[16];
    GetCellKey(avatar, avatarCell);
    if (strcmp(avatarCell, localCell) != 0) g_needMoveTo = true;
    else g_moveToStreak = 0; // it is with us: MoveTo worked
    DWORD now = GetTickCount();
    if (g_needMoveTo) {
        // A copy was requested: adopt it as soon as it appears in our cell.
        if (g_cloneBase) {
            TESObjectREFR* clone = FindNewClone(player, g_cloneBase);
            if (clone) { AdoptClone(clone, localCell); return true; }
            if ((DWORD)(now - g_cloneRequestTick) > 3000) {
                LogF("[AVATAR] PlaceAtMe %08X produced no copy; trying MoveTo again", g_cloneBase);
                g_cloneBase = 0;
                g_moveToStreak = 0;
            }
            return false;
        }
        // MoveTo is processed by the engine a little later: at most one per second.
        if (g_lastMoveToTick && (DWORD)(now - g_lastMoveToTick) < 1000) return false;
        g_lastMoveToTick = now;
        // Two MoveTo in a row did nothing: the NPC is stuck in an unloaded cell of
        // another worldspace (e.g. another Imperial City district). Spawn a copy here.
        if (g_moveToStreak >= 2 && avatar->baseForm) {
            g_cloneBase = avatar->baseForm->refID;
            g_cloneRequestTick = now;
            char cmd[48];
            sprintf_s(cmd, "PlaceAtMe %08X 1", g_cloneBase);
            RunOnRef(player, cmd);
            LogF("[AVATAR] %08X is stuck in %s; spawning a copy here (%s, cell %s)",
                g_boundActorRef, avatarCell, cmd, localCell);
            return true;
        }
        g_needMoveTo = false;
        ++g_moveToStreak;
        RunOnRef(avatar, "MoveTo player");
        ++g_moveToCount;
        g_avatarShowTick = now ? now : 1; // v0.34: outfit and face wait until it has settled here
        g_avatarAnim[0] = 0; // replay the current animation after the move
        LogF("[AVATAR] %08X was in %s -> MoveTo player (cell %s, move #%u)",
            g_boundActorRef, avatarCell, localCell, g_moveToCount);
        return true; // SetPos on the next tick, once the move has been processed
    }

    // Show the avatar 100 ms in the past, between the last two samples received,
    // so it moves continuously instead of jumping 10 times per second.
    float x = peer.x, y = peer.y, z = peer.z, yaw = peer.yaw;
    DWORD renderTime = now - kInterpDelayMs;
    if (peer.tick != peer.prevTick && (DWORD)(peer.tick - peer.prevTick) < 500) {
        double span = (double)(DWORD)(peer.tick - peer.prevTick);
        double t = ((double)(LONG)(renderTime - peer.prevTick)) / span;
        // v0.20: a late packet no longer freezes the avatar: it keeps going the same way for
        // up to 250 ms (extrapolation), then waits.
        double tMax = 1.0 + 250.0 / span;
        t = t < 0.0 ? 0.0 : (t > tMax ? tMax : t);
        x = (float)(peer.prevX + (peer.x - peer.prevX) * t);
        y = (float)(peer.prevY + (peer.y - peer.prevY) * t);
        z = (float)(peer.prevZ + (peer.z - peer.prevZ) * t);
        double dyaw = fmod(peer.yaw - peer.prevYaw + 540.0, 360.0) - 180.0; // shortest turn
        yaw = (float)(peer.prevYaw + dyaw * t);
    }

    // v0.35: nothing is done to the avatar until it has settled (3D loaded, 1 s after an Enable or a
    // MoveTo). The engine loads its 3D on a worker thread at that moment, and a PlayGroup / weapon
    // animation sent meanwhile crashed that thread (null actor at 0x6A8969, host log 16:16:51).
    bool settled = AvatarSettled(avatar, now);
    if (!settled) {
        static DWORD s_settleLog = 0;
        if ((DWORD)(now - s_settleLog) > 1000) {
            s_settleLog = now;
            LogV("[AVATAR] %08X: settling (3D %s): left alone for a moment", g_boundActorRef, avatar->niNode ? "loaded" : "not loaded");
        }
        return true;
    }

    // Re-apply every tick even if the remote player stands still: this pins the
    // NPC and leaves its AI no time to walk away.
    char cmd[128];
    g_step = "avatar horse";
    bool riding = UpdateAvatarHorse(avatar, peer, x, y, z, yaw, now);
    g_step = "avatar sit";
    bool seated = !riding && UpdateAvatarSit(avatar, peer, now); // v0.23: chairs, benches, beds
    g_step = "avatar icon";
    UpdateAvatarIcon(avatar, peer, now); // v0.25: talking / trading icon
    g_step = "avatar move";
    if (!riding && !seated && !(g_avatarDown && (DWORD)(now - g_avatarDownTick) > 500)) {
        MoveRef(avatar, x, y, z, yaw);
    }

    // v0.15: sneaking and weapon drawn, applied when they change.
    int flags = peer.flags & (kFlag_Sneak | kFlag_Weapon);
    if (flags != g_avatarFlags) {
        int changed = g_avatarFlags < 0 ? (kFlag_Sneak | kFlag_Weapon) : (flags ^ g_avatarFlags);
        if (changed & kFlag_Sneak) RunOnRef(avatar, (flags & kFlag_Sneak) ? "SetForceSneak 1" : "SetForceSneak 0");
        if (changed & kFlag_Weapon) {
            bool out = (flags & kFlag_Weapon) != 0;
            // The engine flips its weapon-out state at the "attach" key of the draw/sheathe
            // animation (v0.15.1 set the final state first, so the animation inverted it).
            // Start from the opposite state and play the animation, like the game does,
            // letting the NPC free 1.5 s so the animation keys are processed.
            int state = AvatarWeaponOut(avatar, -1);
            if (g_avatarFlags < 0 && !out) AvatarWeaponOut(avatar, 0); // first time, weapon away
            else StartWeaponAnim(avatar, out, now);
            // Check the result in 2 s (the NPC stays restrained: its AI would sheathe at once).
            g_avatarFreeUntil = now + 2000;
            if (!g_avatarFreeUntil) g_avatarFreeUntil = 1;
            LogF("[ACTION] avatar %08X: %s (engine state before the animation: %d)", g_boundActorRef,
                 out ? "draws its weapon" : "sheathes its weapon", state);
        }
        g_avatarFlags = flags;
        g_avatarAnim[0] = 0; // walking and idle look different when sneaking or armed
        LogF("[ACTION] avatar %08X: sneak %s, weapon %s", g_boundActorRef,
             (flags & kFlag_Sneak) ? "on" : "off", (flags & kFlag_Weapon) ? "out" : "away");
    }

    // Attacks, spells, blocks, dodges, jumps: played once per new action of the other player.
    if (g_avatarActSeq < 0) {
        g_avatarActSeq = peer.actSeq; // just (re)appeared: do not replay an old action
    } else if (peer.actSeq != g_avatarActSeq) {
        g_avatarActSeq = peer.actSeq;
        // Equip/Unequip are played with the weapon flag above (playing them twice flips back).
        bool weaponAnim = strcmp(peer.act, "Equip") == 0 || strcmp(peer.act, "Unequip") == 0;
        bool bowAim = strcmp(peer.act, "AttackBow") == 0; // played when the arrow leaves (below)
        bool mountBusy = g_horseMount == 1 || g_horseMount == 4 || (g_horseRef && g_horseMount == 0);
        bool castAnim = strncmp(peer.act, "Cast", 4) == 0; // played by the engine with the spell itself
        if (IsKnownAction(peer.act) && !weaponAnim && !bowAim && !castAnim && !mountBusy && !seated && !g_avatarDown) {
            sprintf_s(cmd, "PlayGroup %s 1", peer.act);
            RunOnRef(avatar, cmd);
            g_avatarActTick = now;
            g_avatarActing = true;
            LogF("[ACTION] avatar %08X: %s (#%d)", g_boundActorRef, peer.act, peer.actSeq);
        }
    }
    if (g_avatarActing) {
        DWORD age = now - g_avatarActTick;
        bool peerActing = (peer.flags & kFlag_Acting) != 0;
        bool holdingBlock = peerActing && strcmp(peer.act, "BlockIdle") == 0;
        // Let the action play at least 0.4 s, at most 1.5 s (except a held block).
        if ((!peerActing && age > 400) || (age > 1500 && !holdingBlock)) {
            g_avatarActing = false;
            g_avatarAnim[0] = 0; // back to walking / idle
            if (strcmp(peer.act, "BlockIdle") == 0) g_avatarBlockEnd = now;
        }
    }
    if (g_avatarBlockEnd && (DWORD)(now - g_avatarBlockEnd) > 400) {
        g_avatarBlockEnd = 0;
        if (IsGroupPlaying(avatar, 27)) { // kAnimGroup_BlockIdle still looping
            int want = (g_avatarFlags > 0 && (g_avatarFlags & kFlag_Weapon)) ? 1 : 0;
            AvatarWeaponOut(avatar, want);
            SafeUpdate3D(avatar);
            g_avatarAnim[0] = 0;
            LogV("[ACTION] avatar %08X: block animation did not stop; 3D rebuilt", g_boundActorRef);
        }
    }

    // v0.20: the other player died (until they load a save): the avatar falls unconscious.
    bool deadNow = (peer.flags & kFlag_Dead) != 0;
    if (deadNow != g_avatarDown) {
        g_avatarDown = deadNow;
        g_avatarDownTick = now;
        if (deadNow) {
            // A restrained actor plays no fall: free it, then "kill" it. The automatic avatar is
            // essential, so it collapses (ragdoll) and lies unconscious instead of dying.
            if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 0");
            ++g_ownDamageDepth;
            if (g_avatarAuto) RunOnRef(avatar, "Kill");
            else { char push[48]; sprintf_s(push, "PushActorAway %08X 3", avatar->refID); RunOnRef(player, push); }
            --g_ownDamageDepth;
        } else {
            RunOnRef(avatar, "SetUnconscious 0");
            if (EvalCondition("GetDead", avatar, 0) != 0) RunOnRef(avatar, "Resurrect 1");
            if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 1");
            g_avatarFlags = -1; // sneak / weapon again
        }
        g_avatarAnim[0] = 0;
        LogF("[AVATAR] %08X: player %u %s", g_boundActorRef, peer.id, deadNow ? "died (avatar collapses)" : "is alive again (avatar gets up)");
    }
    // Once down, keep it down: an essential actor gets up by itself after a while.
    if (g_avatarDown && (DWORD)(now - g_avatarDownTick) > 2000 && (DWORD)(now - g_avatarDownTick) < 2100 + g_cfgApplyMs)
        RunOnRef(avatar, "SetUnconscious 1");
    // v0.48: the other player is down and can be helped. Standing next to the avatar for 3 s revives.
    {
        static std::map<UInt32, DWORD> s_near;   // player id -> since when we stand next to them
        static std::set<UInt32> s_told;          // "is down" already shown
        bool canHelp = (peer.flags & kFlag_Down) && g_cfgRevive;
        if (!canHelp) { s_near.erase(peer.id); s_told.erase(peer.id); }
        else {
            char who[40] = "";
            int n = 0;
            for (const char* c = peer.name; *c && n < 24; ++c)
                if (isalnum((unsigned char)*c) || *c == ' ' || *c == '-' || *c == '_' || *c == '.') who[n++] = *c;
            who[n] = 0;
            if (!who[0]) sprintf_s(who, "Player %u", peer.id);
            char text[160];
            if (!s_told.count(peer.id)) {
                s_told.insert(peer.id);
                sprintf_s(text, "%s is down. Stand next to them for 3 seconds to revive them.", who);
                ShowInGameMessage(text);
                LogF("[REVIVE] player %u is down (avatar %08X)", peer.id, g_boundActorRef);
            }
            if (g_localDown || !PlayerWithin(avatar, 220.0f)) s_near.erase(peer.id);
            else {
                auto it = s_near.find(peer.id);
                if (it == s_near.end()) {
                    s_near[peer.id] = now;
                    sprintf_s(text, "Reviving %s: stay close.", who);
                    ShowInGameMessage(text);
                } else if ((DWORD)(now - it->second) >= 3000) {
                    it->second = now; // again in 3 s if the message got lost
                    char payload[64];
                    sprintf_s(payload, "{\"type\":\"sig\",\"k\":\"revive\",\"to\":%u}\n", peer.id);
                    SendLine(payload);
                    LogF("[REVIVE] you revived player %u", peer.id);
                }
            }
        }
    }
    // v0.20: one arrow here for each arrow the other player shot, in the direction they aimed.
    if (g_avatarArrowSeq < 0) g_avatarArrowSeq = peer.arrowSeq;
    else if (peer.arrowSeq != g_avatarArrowSeq) {
        g_avatarArrowSeq = peer.arrowSeq;
        if (!riding) {
            RunOnRef(avatar, "PlayGroup AttackBow 1");
            g_avatarActTick = now;
            g_avatarActing = true;
            g_arrowJobs.push_back({avatar->refID, peer.yaw, peer.pitch, now + 350});
            LogF("[ACTION] avatar %08X: shoots an arrow (#%d)", g_boundActorRef, peer.arrowSeq);
        }
    }
    if (g_avatarAuto) ApplyPeerSheet(avatar, peer);
    // Swimming: the walk animations become swim animations.
    bool swim = (peer.flags & kFlag_Swim) != 0;
    if (swim != g_avatarSwim) { g_avatarSwim = swim; g_avatarAnim[0] = 0; }

    // End of the free window used to draw/sheathe the weapon.
    if (g_avatarFreeUntil && (LONG)(now - g_avatarFreeUntil) >= 0) {
        g_avatarFreeUntil = 0;
        if (g_cfgRestrainAvatar) RunOnRef(avatar, "SetRestrained 1");
        int want = (g_avatarFlags & kFlag_Weapon) ? 1 : 0;
        int state = AvatarWeaponOut(avatar, -1);
        g_avatarAnim[0] = 0;
        LogF("[ACTION] avatar %08X: weapon state %d after the animation (wanted %d)", g_boundActorRef, state, want);
    }

    // Standing still while turning: the engine makes the avatar run on the spot when its
    // angle changes. Remove its movement bits so it keeps the idle animation.
    if (!riding && strcmp(peer.anim, "idle") == 0 && !g_avatarActing && !g_avatarDown) {
        static int s_lastMoveFlags = -2;
        int mf = FixAvatarMoveFlags(avatar, true);
        if (mf != s_lastMoveFlags && mf > 0 && (mf & 0x033F)) {
            LogF("[ANIM] avatar %08X: engine movement flags %04X cleared (other player stands still)",
                 g_boundActorRef, mf);
            if (strcmp(g_avatarAnim, "idle") == 0) g_avatarAnim[0] = 0; // replay Idle
        }
        s_lastMoveFlags = mf;
    }

    // v0.51: the avatar is an NPC to the engine: hit by our player, its AI started a fight or a flight,
    // and being restrained it ran on the spot (on the other PC, that player was standing normally).
    // Combat stopped as soon as it starts, then the other player's animation is played again.
    static std::map<UInt32, DWORD> s_avatarCombatCheck;
    DWORD& combatTick = s_avatarCombatCheck[avatar->refID];
    if ((DWORD)(now - combatTick) >= 250) {
        combatTick = now;
        if (EvalCondition("IsInCombat", avatar, 0) != 0) {
            RunOnRef(avatar, "StopCombat");
            g_avatarAnim[0] = 0; // replay below: the fleeing run is replaced
            static DWORD s_note = 0;
            if ((DWORD)(now - s_note) > 10000) {
                s_note = now;
                LogF("[AVATAR] %08X: its AI started a fight or a flight (hit?); stopped", avatar->refID);
            }
        }
    }
    if (s_avatarCombatCheck.size() > 64) s_avatarCombatCheck.clear();
    // Walking / running animation, sent only when the movement style changes.
    static DWORD s_avatarAnimCheck = 0;
    if (!riding && !g_avatarActing && !g_avatarSwim && g_avatarAnim[0] && strcmp(peer.anim, g_avatarAnim) == 0 &&
        (DWORD)(now - s_avatarAnimCheck) >= 500) {
        s_avatarAnimCheck = now;
        if (!IsGroupPlaying(avatar, AnimGroupCodeFor(g_avatarAnim))) g_avatarAnim[0] = 0; // replay below
    }
    if (riding || seated) g_avatarAnim[0] = 0; // the horse moves / it sits; walk again once off it
    else if (!g_avatarActing && !g_avatarDown && strcmp(peer.anim, g_avatarAnim) != 0) {
        strcpy_s(g_avatarAnim, peer.anim);
        sprintf_s(cmd, "PlayGroup %s%s 1", g_avatarSwim ? "Swim" : "",
                  g_avatarSwim && strcmp(peer.anim, "idle") == 0 ? "Idle" : AnimGroupFor(peer.anim));
        RunOnRef(avatar, cmd);
        LogV("[ANIM] avatar %08X: %s (%s)", g_boundActorRef, peer.anim, cmd);
    }
    // v0.16: the avatar shows the other player's health, magicka and fatigue (target it
    // to see its health bar). It is essential: a hit here goes to the real player instead.
    if (!g_avatarEssential && g_avatarAuto) {
        RunOnRef(avatar, "SetRefEssential 1");
        g_avatarEssential = true;
    }
    if (peer.hasStats && (DWORD)(now - g_avatarStatsTick) >= 300) {
        g_avatarStatsTick = now;
        float mine[6];
        if (ReadActorStats(avatar, mine)) {
            // v0.42: the xOBSE OnHealthDamage event never fired for NPC hits on an avatar (no "[COMBAT]
            // avatar of player" line in any log), so a client fighting host-driven NPCs never took
            // damage. The avatar's health is compared with the value we last left it at: a drop that is
            // not ours (we write with ModStat below) is a hit by an NPC here, sent to the real player.
            if (PvpOwnHit(avatar->refID, now)) {
                // v0.47 [PvP] Damage=0: our own player's spell did this; the loop below gives it back.
                if (g_avatarHealthSeen > 0.0f && mine[0] < g_avatarHealthSeen - 0.5f)
                    LogV("[PVP] avatar of player %u lost %.1f health to your own hit: not sent (Damage=0)", peer.id,
                         (double)(g_avatarHealthSeen - mine[0]));
            } else if (g_cfgNpcRole == kNpc_Host && !g_avatarDown && g_avatarHealthSeen > 0.0f && mine[0] < g_avatarHealthSeen - 0.5f) {
                float dmg = g_avatarHealthSeen - mine[0];
                if (dmg > 100000.0f) dmg = 100000.0f;
                char payload[96];
                sprintf_s(payload, "{\"type\":\"hit\",\"to\":%u,\"dmg\":%.1f}\n", peer.id, (double)dmg);
                SendLine(payload);
                LogF("[COMBAT] avatar of player %u lost %.1f health here (hit by an NPC) -> sent to that player", peer.id, (double)dmg);
            }
            g_avatarHealthSeen = -1.0f;
            for (int i = 0; i < 3; ++i) {
                int wantMax = (int)peer.stats[i * 2 + 1], wantCur = (int)peer.stats[i * 2];
                if (wantMax > 0 && wantMax != g_avatarBaseSet[i]) {
                    sprintf_s(cmd, "SetAV %s %d", kStatNames[i], wantMax);
                    ++g_ownDamageDepth;
                    RunOnRef(avatar, cmd);
                    --g_ownDamageDepth;
                    g_avatarBaseSet[i] = wantMax;
                    if (i == 0) LogF("[STATS] avatar %08X: max health %d", g_boundActorRef, wantMax);
                    continue; // read the new value next time before adjusting the current one
                }
                int delta = wantCur - (int)mine[i * 2];
                if (wantCur > 0 && (delta >= 1 || delta <= -1)) ModStat(avatar, i, delta);
                if (i == 0 && wantCur > 0) g_avatarHealthSeen = (float)wantCur; // what we leave it at
            }
        }
    }
    g_step = "avatar look";
    if (g_avatarAuto && settled) ApplyPeerLook(avatar, peer.id); // only on the plugin's own copy
    // v0.41: the game shows the NPC base's name when you look at the avatar: our own copy of the
    // base takes the player's name (xOBSE SetName on the reference renames its base).
    if (g_avatarAuto && g_avatarCloneBase && peer.name[0] && strcmp(peer.name, g_avatarNameSet) != 0) {
        char clean[32] = "";
        int n = 0;
        for (const char* c = peer.name; *c && n < 24; ++c)
            if (isalnum((unsigned char)*c) || *c == ' ' || *c == '-' || *c == '_' || *c == '.') clean[n++] = *c;
        clean[n] = 0;
        strcpy_s(g_avatarNameSet, peer.name);
        if (clean[0]) {
            char cmd[64];
            sprintf_s(cmd, "SetName \"%s\"", clean);
            RunOnRef(avatar, cmd);
            RememberAvatarName(clean); // v0.47: a copy saved in a game is recognised by this name
            LogF("[AVATAR] %08X is now named \"%s\" (player %u)", g_boundActorRef, clean, peer.id);
        }
    }
    g_step = "avatar equipment";
    g_equipListApplied = false;
    g_equipRedraw = 0;
    if (settled) SyncAvatarEquipment(avatar, peer, now);
    if ((g_equipListApplied || g_equipRedraw) && g_avatarFlags >= 0 && (g_avatarFlags & kFlag_Weapon)) {
        // v0.26: the weapon changed while drawn (sword -> bow): the hand kept the old mesh until a
        // sheathe/draw. v0.46: the old weapon was put away before its removal, and the new one is
        // taken in hand 300 ms later without animation and without a rebuild (a rebuild only when
        // the old one could not be moved).
        int mode = g_equipRedraw == 2 ? 1 : 0;
        bool jobPending = false;
        for (auto& j : g_weaponJobs) {
            if (j.ref != avatar->refID) continue;
            jobPending = true;
            if (j.mode == 2) { j.mode = mode; j.out = true; j.tries = 0; j.until = now + 300; }
            else if (mode == 1) j.mode = 1;
        }
        if (!jobPending) g_weaponJobs.push_back({avatar->refID, true, now + 300, 0, mode});
    }
    // The engine (equipment change, its own AI) sometimes puts the weapon back or takes it out
    // by itself: every 2 s, once the draw/sheathe is over, redo it if the state is not the wanted one.
    static DWORD s_weaponCheck = 0;
    if (g_avatarFlags >= 0 && !g_avatarFreeUntil && !g_avatarActing && !riding && !seated && !g_avatarDown && (DWORD)(now - s_weaponCheck) >= 2000) {
        s_weaponCheck = now;
        int want = (g_avatarFlags & kFlag_Weapon) ? 1 : 0;
        int state = AvatarWeaponOut(avatar, -1);
        bool jobPending = false;
        for (auto& j : g_weaponJobs) if (j.ref == avatar->refID) jobPending = true;
        if (state >= 0 && state != want && !jobPending) {
            StartWeaponAnim(avatar, want != 0, now);
            g_avatarFreeUntil = now + 2000;
            if (!g_avatarFreeUntil) g_avatarFreeUntil = 1;
            LogF("[ACTION] avatar %08X: weapon %s again (the engine changed its state to %d)", g_boundActorRef,
                 want ? "drawn" : "put away", state);
        }
    }
    g_lastApplyTick = now;
    g_lastSkipReason[0] = 0;
    if (verbose)
        LogF("[AVATAR] Applied ref=%08X (in %s) follows peer %u -> (%.1f, %.1f, %.1f) yaw=%.1f cell=%s",
            g_boundActorRef, avatarCell, peer.id,
            (double)peer.x, (double)peer.y, (double)peer.z, (double)peer.yaw, peer.cell);
    return true;
}

// ---------------------------------------------------------------- v0.20 one avatar per player
// The avatar code works on the globals above. Each connected player gets a slot holding its own
// copy of them; the slot being worked on is swapped into the globals (one slot per tick each).
// Outside RunAvatars the globals hold the slot of the lowest player id.
#define OLAN_AVATAR_FIELDS(X) X(g_boundActorRef) X(g_needMoveTo) X(g_lastApplyTick) X(g_lastMoveToTick) \
    X(g_avatarAnim) X(g_avatarFlags) X(g_avatarActSeq) X(g_avatarActTick) X(g_avatarActing) X(g_avatarFreeUntil) \
    X(g_avatarStatsTick) X(g_avatarBaseSet) X(g_avatarEssential) X(g_avatarDown) X(g_avatarDownTick) X(g_avatarBlockEnd) X(g_avatarArrowSeq) \
    X(g_avatarSheetVer) X(g_avatarSwim) X(g_avatarBountySeen) X(g_avatarCloneBase) X(g_followPeerId) X(g_avatarHidden) X(g_cloneBase) \
    X(g_cloneRequestTick) X(g_moveToStreak) X(g_avatarAuto) X(g_spawnBase) X(g_spawnTick) X(g_horseRef) \
    X(g_horseBase) X(g_horseSpawnBase) X(g_horseSpawnTick) X(g_horseMountTick) X(g_horseLeaveTick) X(g_horseMount) \
    X(g_horseAnim) X(g_horseIsReal) X(g_horseTries) X(g_horseOrigOwner) X(g_horseOwnerChanged) X(g_lookAppliedPeer) X(g_lookAppliedVersion) X(g_appliedEquipPeer) X(g_appliedEquipVersion) \
    X(g_equipMore) X(g_equipPasses) X(g_equipStageNew) X(g_equipStageChanged) X(g_lastEquipSyncTick) X(g_lastSkipReason) X(g_avatarSit) X(g_avatarSitTick) X(g_avatarSitFurn) X(g_avatarSitTries) \
    X(g_avatarIconRef) X(g_avatarIconKind) X(g_avatarIconTick) X(g_avatarShowTick) X(g_avatarNameSet) X(g_avatarHealthSeen)
struct AvatarCtx {
#define OLAN_DECL(g) std::remove_reference<decltype(g)>::type m_##g;
    OLAN_AVATAR_FIELDS(OLAN_DECL)
#undef OLAN_DECL
};
struct AvatarSlot { bool used; UInt32 peer; AvatarCtx ctx; };
static AvatarSlot g_slots[kMaxPeers] = {};
static int g_curSlot = -1;          // slot whose values are in the globals (-1 = none yet)
static AvatarCtx g_freshCtx;        // the globals' starting values (taken at plugin load)

static void SaveCtx(AvatarCtx& c) {
#define OLAN_SAVE(g) memcpy(&c.m_##g, &g, sizeof(g));
    OLAN_AVATAR_FIELDS(OLAN_SAVE)
#undef OLAN_SAVE
}
static void LoadCtx(const AvatarCtx& c) {
#define OLAN_LOAD(g) memcpy(&g, &c.m_##g, sizeof(g));
    OLAN_AVATAR_FIELDS(OLAN_LOAD)
#undef OLAN_LOAD
}
static void SwitchSlot(int i) {
    if (i == g_curSlot || i < 0) return;
    if (g_curSlot >= 0) SaveCtx(g_slots[g_curSlot].ctx);
    LoadCtx(g_slots[i].ctx);
    g_curSlot = i;
}
static UInt32 SlotAvatarId(int i) { return i == g_curSlot ? g_boundActorRef : g_slots[i].ctx.m_g_boundActorRef; }

// Runs fn with each player's avatar in the globals (or once on the globals if there is none).
static void ForEachAvatar(void (*fn)()) {
    int cur = g_curSlot, ran = 0;
    for (int i = 0; i < kMaxPeers; ++i) {
        if (!g_slots[i].used) continue;
        SwitchSlot(i);
        fn();
        ++ran;
    }
    if (!ran) fn();
    if (cur >= 0) SwitchSlot(cur);
}

static bool IsAvatarRef(UInt32 ref) {
    if (!ref) return false;
    if (ref == g_boundActorRef) return true;
    for (int i = 0; i < kMaxPeers; ++i) if (g_slots[i].used && SlotAvatarId(i) == ref) return true;
    return false;
}
// Player id whose avatar this is (0 = not an avatar).
static UInt32 PeerOfAvatar(UInt32 ref) {
    for (int i = 0; i < kMaxPeers; ++i) if (g_slots[i].used && ref && SlotAvatarId(i) == ref) return g_slots[i].peer;
    if (ref && ref == g_boundActorRef) {
        PeerState p;
        if (GetFollowedPeer(p)) return p.id;
    }
    return 0;
}
// The avatar of a player here, if it is shown.
static TESObjectREFR* AvatarOfPeer(UInt32 peer) {
    for (int i = 0; i < kMaxPeers; ++i) {
        if (!g_slots[i].used || g_slots[i].peer != peer) continue;
        bool hidden = i == g_curSlot ? g_avatarHidden : g_slots[i].ctx.m_g_avatarHidden;
        UInt32 id = SlotAvatarId(i);
        TESForm* f = id && !hidden ? kLookupFormByID(id) : nullptr;
        if (!f || (f->typeID != kFormType_ACHR && f->typeID != kFormType_ACRE) || (f->flags & TESForm::kFormFlags_Deleted))
            return nullptr;
        return static_cast<TESObjectREFR*>(f);
    }
    return g_curSlot < 0 && !g_avatarHidden ? ResolveAvatar() : nullptr;
}
static void ForgetAvatarAnim(UInt32 ref) {
    for (int i = 0; i < kMaxPeers; ++i)
        if (g_slots[i].used && SlotAvatarId(i) == ref) {
            if (i == g_curSlot) g_avatarAnim[0] = 0; else g_slots[i].ctx.m_g_avatarAnim[0] = 0;
        }
    if (g_curSlot < 0 && ref == g_boundActorRef) g_avatarAnim[0] = 0;
}

static void RunAvatars(DWORD now) {
    UInt32 ids[kMaxPeers];
    int n = 0;
    EnterCriticalSection(&g_lock);
    for (auto& p : g_peers) if (p.active && n < kMaxPeers) ids[n++] = p.id;
    LeaveCriticalSection(&g_lock);
    std::sort(ids, ids + n);
    // Players who left: remove their avatar, free the slot.
    for (int i = 0; i < kMaxPeers; ++i) {
        if (!g_slots[i].used || std::find(ids, ids + n, g_slots[i].peer) != ids + n) continue;
        SwitchSlot(i);
        LogF("[AVATAR] player %u left", g_slots[i].peer);
        if (g_avatarAuto) RemoveAutoAvatar("player left");
        else HideAvatar("player left");
        if (g_avatarCloneBase) g_spareBases.push_back(g_avatarCloneBase);
        g_slots[i].used = false;
        LoadCtx(g_freshCtx);
        g_curSlot = -1;
    }
    int primary = -1;
    for (int k = 0; k < n; ++k) {
        int idx = -1;
        for (int i = 0; i < kMaxPeers; ++i) if (g_slots[i].used && g_slots[i].peer == ids[k]) idx = i;
        if (idx < 0) {
            for (int i = 0; i < kMaxPeers && idx < 0; ++i) if (!g_slots[i].used) idx = i;
            if (idx < 0) continue;
            g_slots[idx].used = true;
            g_slots[idx].peer = ids[k];
            if (g_curSlot < 0) {
                g_curSlot = idx;               // the globals (maybe an OLANBind NPC) go to the first player
            } else {
                g_slots[idx].ctx = g_freshCtx;
                SwitchSlot(idx);
            }
            g_followPeerId = ids[k];
            if (n > 1 || k > 0) LogF("[AVATAR] player %u gets avatar slot %d", ids[k], idx);
        }
        if (primary < 0) primary = idx;
        // Only one other player: no avatar choice to make (same behaviour as before v0.20).
        SwitchSlot(idx);
        g_followPeerId = n > 1 ? ids[k] : 0;
        MaybeCreateAvatar(now);
        if (g_autoApply && g_boundActorRef && (DWORD)(now - g_lastApplyTick) >= g_cfgApplyMs) ApplyRemote(false);
    }
    if (primary >= 0) SwitchSlot(primary);
}

// v0.20: each avatar gets its own copy of the Male/Female base (the look of one player no longer
// changes another player's avatar). Same steps as xOBSE's CloneForm: CreateFormInstance
// 0x447DF0, TESForm::CopyFrom, DataHandler add 0x44D950, created-objects list 0x459800 (saved
// with the game, so a saved avatar still has its base when the save is loaded).
typedef void* (__cdecl* _OlanCreateForm)(UInt8);
static UInt32 CloneBaseRaw(TESForm* src) {
    TESForm* clone = (TESForm*)((_OlanCreateForm)0x00447DF0)(src->typeID);
    if (!clone) return 0;
    clone->CopyFrom(src);
    ThisStdCall(0x0044D950, *(void**)0x00B33A98, clone);
    ThisStdCall(0x00459800, *(void**)0x00B33B00, clone);
    return clone->refID;
}
static UInt32 CloneBase(UInt32 baseId) {
    TESForm* src = kLookupFormByID(baseId);
    if (!src || src->typeID != kFormType_NPC) return 0;
    UInt32 id;
    __try { id = CloneBaseRaw(src); }
    __except (EXCEPTION_EXECUTE_HANDLER) { id = 0; }
    if (id && !kLookupFormByID(id)) id = 0;
    LogF(id ? "[AVATAR] own NPC base %08X made from %08X" : "[AVATAR] could not copy base %08X (shared base used)",
         id ? id : baseId, baseId);
    return id;
}

static bool NpcBusyWithPlayer(TESObjectREFR* r, TESObjectREFR* player, bool bounty);
extern std::map<UInt32, DWORD> g_hiddenLocalSpawns;
// ---------------------------------------------------------------- NPC sync (game thread only)
// Host: sends the NPCs loaded around its player. Client: those NPCs are restrained
// (no local AI) and placed/animated from the host stream, like the avatar.
// Deaths go both ways through xOBSE's OnDeath event.
// Loaded exterior cells: SDK TES** at 0x00B333A0, TES::gridCellArray at +0x08,
// GridCellArray::size at +0x0C, ::grid (GridEntry {cell, info}, 8 bytes) at +0x10.
static void** const kTESAddr = (void**)0x00B333A0;
static OBSEEventManagerInterface* g_events = nullptr;
static bool g_deathHandlerRegistered = false;
static std::set<UInt32> g_deadRefs;   // actors known dead on this PC
static std::set<UInt32> g_killEcho;   // killed because the other PC asked: do not send back

struct NearNpc { TESObjectREFR* ref; float dist2; };
static NearNpc g_near[256];
static int g_nearCount = 0;

static std::map<UInt32, DWORD> g_claimedByClient; // ref -> last claim seen (host)
// v0.22: the PC whose player hit an NPC last drives it (so the NPC fights that player back).
static std::map<UInt32, DWORD> g_myClaims;        // client: ref -> last time the reason held
static std::map<UInt32, DWORD> g_claimHit;        // client: ref -> last hit by our player (claim kept 3 s)
static std::map<UInt32, DWORD> g_takeBack;        // host: ref -> taken back from a client's claim (our player hit it)
enum { kNpcSt_TakenBack = 0x200, kNpcSt_Dead = 0x400 }; // extra bits in the snapshot state
static bool TakeBackFresh(UInt32 ref) {
    auto it = g_takeBack.find(ref);
    return it != g_takeBack.end() && (DWORD)(GetTickCount() - it->second) < 5000;
}
static bool ActorDead(TESObjectREFR* r) { return EvalCondition("GetDead", r, 0) != 0; }
static bool PlayerWithin(TESObjectREFR* r, float dist) {
    TESObjectREFR* player = GetPlayerRef();
    float* a = player ? player->GetPos() : nullptr;
    float* b = r ? r->GetPos() : nullptr;
    if (!a || !b) return false;
    double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz < (double)dist * dist;
}
static bool IsAvatarHorse(UInt32 ref) {
    if (ref && ref == g_horseRef) return true;
    for (int i = 0; i < kMaxPeers; ++i)
        if (g_slots[i].used && (i == g_curSlot ? g_horseRef : g_slots[i].ctx.m_g_horseRef) == ref) return true;
    return false;
}
static bool IsSyncableActor(TESObjectREFR* r) {
    if (!r || (r->typeID != kFormType_ACHR && r->typeID != kFormType_ACRE)) return false;
    if (r->typeID == kFormType_ACRE && (HorseOrRider(r) || IsAvatarHorse(r->refID))) return false; // ridden horse
    auto cl = g_claimedByClient.find(r->refID);
    if (cl != g_claimedByClient.end() && (DWORD)(GetTickCount() - cl->second) < 3000) return false; // a client drives it
    // v0.20: spawned actors (FF...) are shared too (leveled creatures, script spawns), but not
    // the avatars, their horses, or the copies a client made of the host's actors.
    if (r->refID == 0x14 || IsAvatarRef(r->refID) || g_knownClones.count(r->refID)) return false;
    if (r->flags & (TESForm::kFormFlags_Deleted | TESForm::kFormFlags_InitiallyDisabled | 0x800)) return false;
    return r->niNode != nullptr; // 3D loaded
}

// v0.20: NPCs are collected around the host AND around the other players in the same place
// (up to the cells the host has loaded), so a player away from the host still sees them move.
static float g_nearCenters[kMaxPeers + 1][3];
static int g_nearCenterCount = 0;

static std::set<UInt32> g_sharedLastTime;   // v0.20: NPCs in the previous snapshot (hysteresis)
static void AddCellActors(TESObjectCELL* cell, const float* /*unused*/, float range2) {
    for (TESObjectCELL::ObjectListEntry* e = &cell->objectList; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (!IsSyncableActor(r)) continue; // v0.22: dead ones included, flagged kNpcSt_Dead
        float* p = r->GetPos();
        float best = -1;
        for (int c = 0; c < g_nearCenterCount; ++c) {
            float dx = p[0] - g_nearCenters[c][0], dy = p[1] - g_nearCenters[c][1], dz = p[2] - g_nearCenters[c][2];
            float d2 = dx * dx + dy * dy + dz * dz;
            if (best < 0 || d2 < best) best = d2;
        }
        float limit2 = g_sharedLastTime.count(r->refID) ? range2 * 1.69f : range2; // 1.3x once shared
        if (best >= 0 && best <= limit2 && g_nearCount < 256) g_near[g_nearCount++] = {r, best};
    }
}

static int CollectNearbyActorsRaw(TESObjectREFR* player) {
    g_nearCount = 0;
    TESObjectCELL* cell = player->parentCell;
    if (!cell) return 0;
    float* center = player->GetPos();
    g_nearCenterCount = 1;
    memcpy(g_nearCenters[0], center, sizeof(float) * 3);
    char myCell[16];
    GetCellKey(player, myCell);
    EnterCriticalSection(&g_lock);
    DWORD now = GetTickCount();
    for (auto& p : g_peers)
        if (p.active && p.hasState && (DWORD)(now - p.tick) < 3000 && strcmp(p.cell, myCell) == 0 &&
            g_nearCenterCount <= kMaxPeers) {
            g_nearCenters[g_nearCenterCount][0] = p.x;
            g_nearCenters[g_nearCenterCount][1] = p.y;
            g_nearCenters[g_nearCenterCount][2] = p.z;
            ++g_nearCenterCount;
        }
    LeaveCriticalSection(&g_lock);
    float range2 = g_cfgNpcRange * g_cfgNpcRange;
    void* tes = *kTESAddr;
    UInt8* grid = tes ? *reinterpret_cast<UInt8**>(static_cast<UInt8*>(tes) + 0x08) : nullptr;
    if ((cell->flags0 & TESObjectCELL::kFlags0_Interior) || !grid) {
        AddCellActors(cell, center, range2);
        return g_nearCount;
    }
    UInt32 size = *reinterpret_cast<UInt32*>(grid + 0x0C);
    UInt8* entries = *reinterpret_cast<UInt8**>(grid + 0x10);
    if (!entries || size == 0 || size > 11) { AddCellActors(cell, center, range2); return g_nearCount; }
    for (UInt32 i = 0; i < size * size; ++i) {
        TESObjectCELL* c = *reinterpret_cast<TESObjectCELL**>(entries + i * 8);
        if (c) AddCellActors(c, center, range2);
    }
    return g_nearCount;
}
static int CollectNearbyActors(TESObjectREFR* player) {
    if (!player) return -1;
    __try { return CollectNearbyActorsRaw(player); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static DWORD g_lastNpcSendTick = 0;
static DWORD g_lastNpcLogTick = 0;

// v0.50: which kind of weapon an NPC holds, in three more bits of the snapshot state (bits 11-13):
// 0 = not told (older version), 1 = none, 2..7 = TESObjectWEAP::type + 2 (blade one hand, blade two
// hands, blunt one hand, blunt two hands, staff, bow). The PC that only shows the NPC gives it a
// weapon of that kind from its own inventory: a guard driven by the other PC was fighting with a
// sword there and swinging a bow here.
static int WeaponCodeRaw(TESObjectREFR* r) {
    char* proc = ActorProcessRaw(r, false);
    if (!proc) return 0;
    auto* held = *(ExtraContainerChanges::EntryData**)(proc + 0xE4);
    if (!held || !held->type) return 1;
    if (held->type->typeID != kFormType_Weapon) return 0;
    UInt32 t = static_cast<TESObjectWEAP*>(held->type)->type;
    return t <= 5 ? (int)t + 2 : 0;
}
static int WeaponCode(TESObjectREFR* r) {
    __try { return WeaponCodeRaw(r); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// A weapon of this kind that the actor owns: its base's container, corrected by what the reference
// gained or lost since.
static UInt32 FindWeaponOfTypeRaw(TESObjectREFR* r, UInt32 wtype) {
    struct Have { UInt32 id; int count; } have[24];
    int n = 0;
    TESForm* base = r->baseForm;
    if (base && (base->typeID == kFormType_NPC || base->typeID == kFormType_Creature)) {
        int guard = 0;
        for (TESContainer::Entry* e = &static_cast<TESActorBase*>(base)->container.list; e && guard < 256; e = e->next, ++guard) {
            TESContainer::Data* d = e->data;
            if (!d || !d->type || d->type->typeID != kFormType_Weapon) continue;
            if (static_cast<TESObjectWEAP*>(d->type)->type != wtype || n >= 24) continue;
            have[n++] = {d->type->refID, d->count};
        }
    }
    ExtraContainerChanges* xc = GetContainerChanges(r);
    if (xc && xc->data && xc->data->objList) {
        int guard = 0;
        for (RawNode* node = reinterpret_cast<RawNode*>(xc->data->objList); node && guard < 512; node = node->next, ++guard) {
            auto* entry = static_cast<ExtraContainerChanges::EntryData*>(node->item);
            if (!entry || !entry->type || entry->type->typeID != kFormType_Weapon) continue;
            if (static_cast<TESObjectWEAP*>(entry->type)->type != wtype) continue;
            int i = 0;
            while (i < n && have[i].id != entry->type->refID) ++i;
            if (i < n) have[i].count += entry->countDelta;
            else if (n < 24) have[n++] = {entry->type->refID, entry->countDelta};
        }
    }
    for (int i = 0; i < n; ++i) if (have[i].count > 0) return have[i].id;
    return 0;
}
static UInt32 FindWeaponOfType(TESObjectREFR* r, UInt32 wtype) {
    __try { return FindWeaponOfTypeRaw(r, wtype); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// v0.16 NPC combat state for the snapshot: action index + 1 (0 = none) | weapon out << 8.
static int NpcStateRaw(TESObjectREFR* r) {
    char* proc = ActorProcessRaw(r, false);
    if (!proc) return 0;
    UInt64 groups = 0;
    CollectGroupsRaw(*(char**)(proc + 0x17C), groups);
    int act = 0;
    for (int i = 0; i < (int)(sizeof(kActionGroups) / sizeof(kActionGroups[0])); ++i)
        if (groups & (1ull << kActionGroups[i].group)) { act = i + 1; break; }
    return act | ((*(UInt8*)(proc + 0x115) ? 1 : 0) << 8) | ((WeaponCodeRaw(r) & 7) << 11); // v0.50
}
static int NpcState(TESObjectREFR* r) {
    __try { return NpcStateRaw(r); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static bool SendNpcSnapshot(DWORD now) {
    if (g_cfgNpcRole != kNpc_Host || (DWORD)(now - g_lastNpcSendTick) < g_cfgNpcSendMs) return true;
    g_lastNpcSendTick = now;
    TESObjectREFR* player = GetPlayerRef();
    int n = CollectNearbyActors(player);
    if (n < 0) { WriteLog("[NPC] Could not read loaded cells"); return true; }
    std::sort(g_near, g_near + n, [](const NearNpc& a, const NearNpc& b) { return a.dist2 < b.dist2; });
    if (n > g_cfgNpcMax) n = g_cfgNpcMax;
    g_sharedLastTime.clear();
    for (int i = 0; i < n; ++i) g_sharedLastTime.insert(g_near[i].ref->refID);
    char cell[16];
    GetCellKey(player, cell);
    char buf[7800];
    int len = sprintf_s(buf, "{\"type\":\"npcs\",\"cell\":\"%s\",\"list\":[", cell);
    int sent = 0, corpses = 0;
    for (int i = 0; i < n && len < (int)sizeof(buf) - 90; ++i) {
        TESObjectREFR* r = g_near[i].ref;
        float* p = r->GetPos();
        float hp = ReadHealth(r);
        // v0.22: dead actors are shared too (flag), so a player arriving later finds them dead as well.
        bool dead = ActorDead(r);
        if (!dead && g_deadRefs.erase(r->refID)) LogF("[NPC] %08X is alive again here (script): shared again", r->refID); // v0.23
        if (dead && ++corpses > 16) continue;
        int st = dead ? kNpcSt_Dead : NpcState(r);
        if (TakeBackFresh(r->refID)) st |= kNpcSt_TakenBack;
        // v0.20: + the base form really used (a leveled creature can differ from PC to PC).
        len += sprintf_s(buf + len, sizeof(buf) - len, "%s[\"%08X\",%.0f,%.0f,%.0f,%.0f,%.0f,%d,\"%08X\"]",
            sent ? "," : "", r->refID, (double)p[0], (double)p[1], (double)p[2], r->rotZ * 57.29577951308232,
            (double)(hp < 0 ? -1.0f : hp), st, r->baseForm ? r->baseForm->refID : 0);
        ++sent;
    }
    sprintf_s(buf + len, sizeof(buf) - len, "]}\n");
    if (!SendLine(buf)) return false;
    if ((DWORD)(now - g_lastNpcLogTick) > 10000) {
        g_lastNpcLogTick = now;
        LogF("[NPC] host: sharing %d NPCs around you (cell %s)", sent, cell);
    }
    return true;
}

// Client side state of each puppeted NPC.
struct NpcCtl {
    DWORD weaponFixTick;             // v0.50: last time its weapon was matched to the other PC's
    int weaponFixCode, weaponFixTries;
    float lastX, lastY;              // previous host sample (for speed)
    DWORD lastSampleTick;
    float appliedX, appliedY, appliedZ, appliedYaw;
    DWORD appliedTick, seenTick;
    DWORD restrainTick, idleFixTick;
    int st;                          // last combat state applied (-1 = none yet)
    // v0.18: last two host samples, to move it smoothly between snapshots (like the avatar)
    float hx0, hy0, hz0, hyaw0, hx1, hy1, hz1, hyaw1;
    DWORD ht0, ht1;
    DWORD animCheckTick;             // v0.19: last check that its walk animation still plays
    DWORD hpTick, actTick;
    bool acting;
    char anim[16], candidate[16];
    UInt32 local;                    // v0.20: the actor here (the host's own ID, or our copy of it)
    DWORD blockEnd;                  // v0.20: when its block ended (BlockIdle loops until stopped)
};
static std::map<UInt32, NpcCtl> g_npcCtl;   // by the host's reference ID
static DWORD g_lastNpcReleaseCheck = 0;
static DWORD g_lastNpcClientLog = 0;

// ---- v0.20 copies: an actor the host has but we do not (spawned by a script, FF...), or with
// another creature than ours (leveled lists roll differently on each PC), is spawned here from the
// host's base form and driven like the others. Our own different one is disabled meanwhile.
struct NpcSpawn { UInt32 base; DWORD tick; };
static std::map<UInt32, NpcSpawn> g_npcSpawn;      // host ref -> PlaceAtMe sent, copy not seen yet
static std::map<UInt32, UInt32> g_npcCopyOf;       // host ref -> our copy
static std::map<UInt32, UInt32> g_npcHostOf;       // our copy -> host ref
static std::set<UInt32> g_npcHiddenOriginals;      // our actors disabled while a copy stands in

static TESObjectREFR* LookupActor(UInt32 id) {
    TESForm* f = id ? kLookupFormByID(id) : nullptr;
    if (!f || (f->typeID != kFormType_ACHR && f->typeID != kFormType_ACRE) || (f->flags & TESForm::kFormFlags_Deleted))
        return nullptr;
    return static_cast<TESObjectREFR*>(f);
}
// Host reference ID of an actor here that the host drives (0 = not driven).
static UInt32 HostRefOfLocal(UInt32 local) {
    auto it = g_npcHostOf.find(local);
    if (it != g_npcHostOf.end()) return it->second;
    auto c = g_npcCtl.find(local);
    return c != g_npcCtl.end() && (c->second.local == local || !c->second.local) ? local : 0;
}
// Our actor for a host reference ID (the same ID unless we use a copy).
static UInt32 LocalOfHost(UInt32 host) {
    auto it = g_npcCopyOf.find(host);
    return it != g_npcCopyOf.end() ? it->second : host;
}

// v0.49: an NPC of the game (not a copy) that the other PC has close to our player, while ours is
// somewhere else in this world: its own schedule took it away, or its area is not loaded. It was
// simply not shown (first test of 0.48: the guard arresting the other player was invisible here).
// It is brought to our player; once its model is loaded it is driven like the others.
static std::map<UInt32, DWORD> g_npcSummonTick;
static std::map<UInt32, int> g_npcSummonTries;
static void SummonHostNpc(TESObjectREFR* own, const NpcEntry& e, DWORD now) {
    TESObjectREFR* player = GetPlayerRef();
    float* pos = player ? player->GetPos() : nullptr;
    if (!pos) return;
    double dx = e.x - pos[0], dy = e.y - pos[1];
    if (dx * dx + dy * dy > 3500.0 * 3500.0) return; // only when the other PC has it close to us
    static DWORD s_last = 0;
    if ((DWORD)(now - s_last) < 500) return;         // two per second at most
    auto it = g_npcSummonTick.find(own->refID);
    if (it != g_npcSummonTick.end() && (DWORD)(now - it->second) < 6000) return;
    int& tries = g_npcSummonTries[own->refID];
    if (tries >= 3 && it != g_npcSummonTick.end() && (DWORD)(now - it->second) < 60000) return; // disabled here?
    if (g_deadRefs.count(own->refID) || ActorDead(own)) return;
    s_last = now;
    g_npcSummonTick[own->refID] = now;
    ++tries;
    RunOnRef(own, "MoveTo player");
    if (tries == 1) LogF("[NPC] %08X is next to the other player on their PC but elsewhere here: brought over", own->refID);
    else LogV("[NPC] %08X brought over again (try %d)", own->refID, tries);
}
static TESObjectREFR* ResolveHostNpc(const NpcEntry& e, DWORD now, const char* localCell) {
    auto cp = g_npcCopyOf.find(e.ref);
    if (cp != g_npcCopyOf.end()) {
        TESObjectREFR* r = LookupActor(cp->second);
        if (r) return r->niNode ? r : nullptr;
        g_npcHostOf.erase(cp->second);
        g_npcCopyOf.erase(cp);
    }
    TESObjectREFR* own = (e.ref >> 24) == 0xFF ? nullptr : LookupActor(e.ref);
    if (own && (!e.base || (own->baseForm && own->baseForm->refID == e.base))) {
        if (own->flags & TESForm::kFormFlags_InitiallyDisabled) {
            // v0.54: again every 3 s while the other PC drives it, not once per game. Enemies a quest
            // script switches on (the assassins of the prison, ambushes) were enabled here once, then
            // disabled again by our own copy of the quest, which is at another stage: invisible here,
            // and the other PC's copy still hit our player.
            static std::map<UInt32, std::pair<DWORD, int>> s_enabled; // ref -> (last try, tries)
            auto& en = s_enabled[own->refID];
            if (g_cfgObjectSync && (!en.second || (DWORD)(now - en.first) >= 3000) && en.second < 40) {
                en.first = now;
                ++en.second;
                RunOnRef(own, "Enable");
                if (en.second == 1)
                    LogF("[NPC] %08X is active on the PC that drives it but disabled here: enabled (quest script?)", own->refID);
                else if (en.second == 2 || en.second % 10 == 0)
                    LogF("[NPC] %08X was disabled again here (our quest script?): enabled again (%d)", own->refID, en.second);
                if (en.second == 40)
                    LogF("[NPC] %08X keeps being disabled here: left alone", own->refID);
            }
            return nullptr;
        }
        char refCell[16] = "";
        if (own->niNode) GetCellKey(own, refCell);
        if (own->niNode && strcmp(refCell, localCell) == 0) {
            g_npcSummonTries.erase(own->refID);
            return own;
        }
        SummonHostNpc(own, e, now); // v0.49
        return nullptr;
    }
    TESForm* base = e.base ? kLookupFormByID(e.base) : nullptr;
    if (!base || (base->typeID != kFormType_NPC && base->typeID != kFormType_Creature)) return nullptr;
    if (own && !g_npcHiddenOriginals.count(own->refID)) {
        if (!SafeToDisable(own)) return nullptr; // speaking or under a menu: next tick
        RunOnRef(own, "Disable");
        g_npcHiddenOriginals.insert(own->refID);
        LogF("[NPC] client: %08X is another creature on the host (%08X): ours hidden, the host's copied",
             own->refID, e.base);
    }
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return nullptr;
    auto sp = g_npcSpawn.find(e.ref);
    if (sp != g_npcSpawn.end()) {
        TESObjectREFR* found = FindNewRef(player->parentCell, sp->second.base,
                                          base->typeID == kFormType_NPC ? kFormType_ACHR : kFormType_ACRE);
        if (found) {
            g_knownClones.insert(found->refID);
            g_npcCopyOf[e.ref] = found->refID;
            g_npcHostOf[found->refID] = e.ref;
            g_npcSpawn.erase(sp);
            RunOnRef(found, "SetRestrained 1");
            MoveRef(found, e.x, e.y, e.z, e.yaw);
            LogV("[NPC] client: copy %08X stands for host actor %08X (base %08X)", found->refID, e.ref, e.base);
            return found->niNode ? found : nullptr;
        }
        if ((DWORD)(now - sp->second.tick) > 3000) g_npcSpawn.erase(sp);
        return nullptr;
    }
    static DWORD s_lastSpawn = 0;
    if ((DWORD)(now - s_lastSpawn) < 150) return nullptr; // a few per second, never a burst
    s_lastSpawn = now;
    char cmd[48];
    sprintf_s(cmd, "PlaceAtMe %08X 1", e.base);
    RunOnRef(player, cmd);
    g_npcSpawn[e.ref] = {e.base, now};
    return nullptr;
}

// Our own spawned actors (FF: leveled creatures, summons) near the host player: hidden while the
// host drives its own, shown again 10 s after the host moved away or stopped sharing.
std::map<UInt32, DWORD> g_hiddenLocalSpawns;          // our ref -> last time it was near the host
static DWORD g_hideScanTick = 0;

static void ShowLocalSpawns(const char* why) {
    int shown = 0;
    for (auto& kv : g_hiddenLocalSpawns) {
        TESObjectREFR* r = LookupActor(kv.first);
        if (r) { RunOnRef(r, "Enable"); ++shown; }
    }
    if (shown) LogF("[NPC] client: %d local creatures shown again (%s)", shown, why);
    g_hiddenLocalSpawns.clear();
}

static void HideLocalSpawnsRaw(const float* host, float range2, DWORD now) {
    TESObjectREFR* player = GetPlayerRef();
    TESObjectCELL* cell = player ? player->parentCell : nullptr;
    if (!cell) return;
    TESObjectCELL* cells[121];
    int n = 0;
    void* tes = *kTESAddr;
    UInt8* grid = tes ? *reinterpret_cast<UInt8**>(static_cast<UInt8*>(tes) + 0x08) : nullptr;
    UInt32 size = grid ? *reinterpret_cast<UInt32*>(grid + 0x0C) : 0;
    UInt8* entries = grid ? *reinterpret_cast<UInt8**>(grid + 0x10) : nullptr;
    if ((cell->flags0 & TESObjectCELL::kFlags0_Interior) || !entries || size == 0 || size > 11) cells[n++] = cell;
    else for (UInt32 i = 0; i < size * size; ++i) {
        TESObjectCELL* c = *reinterpret_cast<TESObjectCELL**>(entries + i * 8);
        if (c) cells[n++] = c;
    }
    for (int i = 0; i < n; ++i) {
        for (TESObjectCELL::ObjectListEntry* e = &cells[i]->objectList; e; e = e->next) {
            TESObjectREFR* r = e->refr;
            if (!r || (r->typeID != kFormType_ACHR && r->typeID != kFormType_ACRE) || (r->refID >> 24) != 0xFF) continue;
            if (IsAvatarRef(r->refID) || g_knownClones.count(r->refID) || g_npcHostOf.count(r->refID)) continue;
            if (r->typeID == kFormType_ACRE && HorseOrRiderRaw(r)) continue; // ridden (by our player?)
            float* p = r->GetPos();
            float dx = p[0] - host[0], dy = p[1] - host[1], dz = p[2] - host[2];
            if (dx * dx + dy * dy + dz * dz > range2) continue;
            auto it = g_hiddenLocalSpawns.find(r->refID);
            if (it != g_hiddenLocalSpawns.end()) { it->second = now; continue; }
            if (!r->niNode || (r->flags & (TESForm::kFormFlags_Deleted | 0x800)) || !SafeToDisable(r)) continue;
            RunOnRef(r, "Disable");
            g_hiddenLocalSpawns[r->refID] = now;
            LogV("[NPC] client: local creature %08X (base %08X) hidden, the host's one stands for it", r->refID,
                 r->baseForm ? r->baseForm->refID : 0);
        }
    }
}
static void HideLocalSpawns(DWORD now, UInt32 hostPeer, const char* hostCell) {
    if ((DWORD)(now - g_hideScanTick) < 1000) return;
    g_hideScanTick = now;
    float host[3];
    bool have = false;
    EnterCriticalSection(&g_lock);
    for (auto& p : g_peers)
        if (p.active && p.id == hostPeer && p.hasState && (DWORD)(now - p.tick) < 3000 && strcmp(p.cell, hostCell) == 0) {
            host[0] = p.x; host[1] = p.y; host[2] = p.z; have = true;
        }
    LeaveCriticalSection(&g_lock);
    if (have) {
        __try { HideLocalSpawnsRaw(host, g_cfgNpcRange * g_cfgNpcRange, now); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    for (auto it = g_hiddenLocalSpawns.begin(); it != g_hiddenLocalSpawns.end();) {
        if ((DWORD)(now - it->second) > 10000) {
            TESObjectREFR* r = LookupActor(it->first);
            if (r) RunOnRef(r, "Enable");
            it = g_hiddenLocalSpawns.erase(it);
        } else ++it;
    }
}

static void ReleaseNpc(UInt32 id) {
    auto cp = g_npcCopyOf.find(id);
    if (cp != g_npcCopyOf.end()) {
        // Our copy goes away; our own actor (if hidden) comes back.
        TESObjectREFR* copy = LookupActor(cp->second);
        if (copy && SafeToDisable(copy)) { RunOnRef(copy, "Disable"); RunOnRef(copy, "MarkForDelete"); }
        else if (copy) DeleteActorLater(copy->refID); // v0.24: speaking or under a menu: later
        g_npcHostOf.erase(cp->second);
        g_npcCopyOf.erase(cp);
        if (g_npcHiddenOriginals.erase(id)) RunOnRef(LookupActor(id), "Enable");
        return;
    }
    TESObjectREFR* r = LookupActor(id);
    if (r) RunOnRef(r, "SetRestrained 0");
}
static void ReleaseAllNpcs(const char* why) {
    g_npcSpawn.clear();
    ShowLocalSpawns(why);
    if (g_npcCtl.empty() && g_npcCopyOf.empty()) return;
    std::vector<UInt32> ids;
    for (auto& kv : g_npcCtl) ids.push_back(kv.first);
    for (auto& kv : g_npcCopyOf) if (!g_npcCtl.count(kv.first)) ids.push_back(kv.first);
    for (UInt32 id : ids) ReleaseNpc(id);
    LogF("[NPC] client: released %u NPCs (%s)", (unsigned)ids.size(), why);
    g_npcCtl.clear();
}

// v0.22: our player hit a puppet: its health dropped while we were attacking next to it (the xOBSE
// OnHealthDamage event never fired for these hits on the client, so the drop itself is the signal).
// The actor itself: we drive it from now on (client: claim, host: take it back from the claim) so our
// hits count and it fights our player. A copy of a host actor: the damage goes to the PC driving it.
// Returns false when the actor is no longer a puppet here.
static bool PuppetHitByPlayer(TESObjectREFR* r, NpcCtl& c, const NpcEntry& e, int dmg, DWORD now) {
    if (r->refID == e.ref && !g_npcCopyOf.count(e.ref)) {
        if (g_cfgNpcRole == kNpc_Client) {
            g_myClaims[e.ref] = now;
            g_claimHit[e.ref] = now;
            LogF("[NPC] client: taking over %08X (you hit it for %d): it fights you here, the host follows it", e.ref, dmg);
        } else {
            g_takeBack[e.ref] = now;
            g_claimedByClient.erase(e.ref);
            LogF("[NPC] host: %08X taken back from its player (you hit it for %d)", e.ref, dmg);
        }
        ReleaseNpc(e.ref); // SetRestrained 0: its own AI again, and it just got hit by our player
        return false;
    }
    char payload[96];
    sprintf_s(payload, "{\"type\":\"npcdmg\",\"ref\":\"%08X\",\"dmg\":%d}\n", e.ref, dmg);
    SendLine(payload);
    c.hpTick = now + 600; // keep our drop until the driver reports the new health
    LogF("[COMBAT] you hit %08X (our copy %08X) for %d -> sent to the PC driving it", e.ref, r->refID, dmg);
    return true;
}

// v0.16: health, attacks/spells/blocks and weapon of a host-driven NPC. False = no longer a puppet.
static bool ApplyNpcCombat(TESObjectREFR* r, NpcCtl& c, const NpcEntry& e, DWORD now) {
    if (e.hp > 0 && (DWORD)(now - c.hpTick) >= 300) {
        float hp = ReadHealth(r);
        int delta = (int)e.hp - (int)hp;
        if (hp >= 0 && delta >= 1 && (DWORD)(now - g_localAttackTick) < 1500 && PlayerWithin(r, 600.0f)) {
            if (!PuppetHitByPlayer(r, c, e, delta, now)) return false;
        } else if (hp >= 0 && (delta >= 1 || delta <= -1)) {
            ModStat(r, 0, delta);
            c.hpTick = now;
        }
    }
    int act = e.st & 0xFF, weapon = (e.st >> 8) & 1;
    int nActs = (int)(sizeof(kActionGroups) / sizeof(kActionGroups[0]));
    // v0.50: the same kind of weapon as on the PC that drives it.
    int wantCode = (e.st >> 11) & 7;
    if (wantCode >= 2 && (DWORD)(now - c.weaponFixTick) >= 1500) {
        if (wantCode != c.weaponFixCode) { c.weaponFixCode = wantCode; c.weaponFixTries = 0; }
        int mine = WeaponCode(r);
        if (mine != 0 && mine != wantCode && c.weaponFixTries < 3) {
            c.weaponFixTick = now;
            ++c.weaponFixTries;
            UInt32 item = FindWeaponOfType(r, (UInt32)(wantCode - 2));
            if (item) {
                bool out = SetWeaponOutRawSafe(r, -1) == 1; // -1 = read only
                if (out && MoveWeapon(r, false) != 1) AvatarWeaponOut(r, 0);
                char cmd[40];
                sprintf_s(cmd, "EquipItem %08X", item);
                RunOnRef(r, cmd);
                if (weapon) g_weaponJobs.push_back({r->refID, true, now + 300, 0, 0}); // in hand, no animation
                LogF("[NPC] %08X: weapon %08X taken to match the PC that drives it (kind %d, it had kind %d)",
                     r->refID, item, wantCode - 2, mine - 2);
            } else if (c.weaponFixTries == 1) {
                LogF("[NPC] %08X: no weapon of kind %d in its inventory here (it holds kind %d)", r->refID, wantCode - 2, mine - 2);
            }
        }
    }
    if (c.st < 0) {
        // First snapshot: show its weapon as on the host, without replaying an old action.
        if (weapon) StartWeaponAnim(r, true, now);
        c.st = e.st;
        return true;
    }
    int oldAct = c.st & 0xFF, oldWeapon = (c.st >> 8) & 1;
    if (weapon != oldWeapon) {
        StartWeaponAnim(r, weapon != 0, now);
        c.anim[0] = 0;
    }
    if (act != oldAct && act > 0 && act <= nActs) {
        const char* name = kActionGroups[act - 1].name;
        if (strcmp(name, "Equip") != 0 && strcmp(name, "Unequip") != 0 && strncmp(name, "Cast", 4) != 0) {
            char cmd[48];
            sprintf_s(cmd, "PlayGroup %s 1", name);
            RunOnRef(r, cmd);
            c.acting = true;
            c.actTick = now;
        }
    }
    if (c.acting && act == 0 && (DWORD)(now - c.actTick) > 400) {
        c.acting = false;
        c.anim[0] = 0; // walk/idle animation again at the next sample
        c.blockEnd = now;
    }
    if (c.blockEnd && (DWORD)(now - c.blockEnd) > 400) {
        c.blockEnd = 0;
        if (IsGroupPlaying(r, 27)) { AvatarWeaponOut(r, weapon); SafeUpdate3D(r); c.anim[0] = 0; }
    }
    c.st = e.st;    return true;
}

static UInt32 RefResult(double r) { UInt32 id; memcpy(&id, &r, 4); return id; }
// A guard coming for a player with a bounty, an NPC talking to it, or fighting next to it.
static bool NpcBusyWithPlayer(TESObjectREFR* r, TESObjectREFR* player, bool bounty) {
    float* a = r->GetPos();
    float* b = player->GetPos();
    if (!a || !b) return false;
    double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    double d = sqrt(dx * dx + dy * dy + dz * dz);
    if (d < 400 && EvalCondition("IsTalking", r, 0) != 0) return true;
    if (d < 1500 && EvalCondition("IsInCombat", r, 0) != 0 && RefResult(EvalCondition("GetCombatTarget", r, 0)) == 0x14) return true;
    if (bounty && d < 2500 && EvalCondition("IsGuard", r, 0) != 0) return true;
    return false;
}
// Client: NPCs this PC drives itself while they deal with its player (guards coming to arrest it,
// an NPC talking to it, a fight). The host follows them meanwhile.
static DWORD g_claimScanTick = 0;

// fromHost: the host's list (a client applies it); else a client's claims (the host applies them).
static std::map<UInt32, DWORD> g_hostKeeps; // client: NPCs the host said it keeps (its own player deals with them)
static void UpdateClaims(DWORD now) {
    if (g_cfgNpcRole != kNpc_Client || (DWORD)(now - g_claimScanTick) < 500) return;
    g_claimScanTick = now;
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return;
    // v0.50: a player who is down or dead drives nothing. The guards that came for Joueur2 stayed
    // under his PC's control after his death, so they could not react to the host's player.
    if (g_localDown || ActorDead(player)) {
        for (auto& kv : g_myClaims) LogF("[NPC] client: %08X given back to the host (you are down)", kv.first);
        g_myClaims.clear();
        g_claimHit.clear();
        return;
    }
    bool bounty = EvalCondition("GetCrimeGold", player, 0) > 0;
    int n = CollectNearbyActors(player);
    for (int i = 0; i < n; ++i) {
        TESObjectREFR* r = g_near[i].ref;
        if (g_hiddenLocalSpawns.count(r->refID) || g_npcHostOf.count(r->refID)) continue;
        if (!NpcBusyWithPlayer(r, player, bounty)) continue;
        auto kept = g_hostKeeps.find(r->refID);
        if (kept != g_hostKeeps.end()) {
            if ((DWORD)(now - kept->second) < 3000) continue; // the host's own player deals with it
            g_hostKeeps.erase(kept);
        }
        bool fresh = !g_myClaims.count(r->refID);
        g_myClaims[r->refID] = now;
        if (fresh) {
            auto ctl = g_npcCtl.find(r->refID);
            if (ctl != g_npcCtl.end()) { ReleaseNpc(r->refID); g_npcCtl.erase(ctl); }
            LogF("[NPC] client: taking over %08X (it deals with you); the host follows it", r->refID);
        }
    }
    for (auto it = g_claimHit.begin(); it != g_claimHit.end();) {
        if ((DWORD)(now - it->second) > 10000) { it = g_claimHit.erase(it); continue; }
        auto cl = g_myClaims.find(it->first);
        if (cl != g_myClaims.end() && (DWORD)(now - it->second) < 3000) cl->second = now; // v0.22: we hit it lately
        ++it;
    }
    for (auto it = g_myClaims.begin(); it != g_myClaims.end();) {
        if ((DWORD)(now - it->second) > 3000) { LogF("[NPC] client: %08X given back to the host", it->first); it = g_myClaims.erase(it); }
        else ++it;
    }
}

// Client: sends the NPCs it drives (same format as the host's list).
static DWORD g_lastClaimSendTick = 0;
static bool g_claimSentEmpty = true;
static bool SendClaimSnapshot(DWORD now) {
    if (g_cfgNpcRole != kNpc_Client || (DWORD)(now - g_lastClaimSendTick) < g_cfgNpcSendMs) return true;
    g_lastClaimSendTick = now;
    if (g_myClaims.empty() && g_claimSentEmpty) return true;
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return true;
    char cell[16];
    GetCellKey(player, cell);
    char buf[7800];
    int len = sprintf_s(buf, "{\"type\":\"npcclaim\",\"cell\":\"%s\",\"list\":[", cell);
    int sent = 0;
    for (auto& kv : g_myClaims) {
        TESObjectREFR* r = LookupActor(kv.first);
        if (!r || !r->niNode || len >= (int)sizeof(buf) - 90) continue;
        float* p = r->GetPos();
        float hp = ReadHealth(r);
        len += sprintf_s(buf + len, sizeof(buf) - len, "%s[\"%08X\",%.0f,%.0f,%.0f,%.0f,%.0f,%d,\"%08X\"]",
            sent ? "," : "", r->refID, (double)p[0], (double)p[1], (double)p[2], r->rotZ * 57.29577951308232,
            (double)(hp < 0 ? -1.0f : hp), NpcState(r), r->baseForm ? r->baseForm->refID : 0);
        ++sent;
    }
    sprintf_s(buf + len, sizeof(buf) - len, "]}\n");
    g_claimSentEmpty = sent == 0;
    return SendLine(buf);
}

// v0.22: an actor the host reports dead: ours dies too (the same actor, our copy of it, and our own
// spawns of the same base lying there), so nobody meets a dead bandit standing up.
static void KillLocalLikeRaw(const NpcEntry& e) {
    TESObjectREFR* player = GetPlayerRef();
    TESObjectCELL* cell = player ? player->parentCell : nullptr;
    if (!cell || !e.base) return;
    for (TESObjectCELL::ObjectListEntry* o = &cell->objectList; o; o = o->next) {
        TESObjectREFR* r = o->refr;
        if (!r || (r->typeID != kFormType_ACHR && r->typeID != kFormType_ACRE) || (r->refID >> 24) != 0xFF) continue;
        if (!r->baseForm || r->baseForm->refID != e.base || IsAvatarRef(r->refID) || g_knownClones.count(r->refID)) continue;
        if (g_npcHostOf.count(r->refID) || (r->flags & TESForm::kFormFlags_Deleted)) continue;
        float* p = r->GetPos();
        if (!p || fabs(p[0] - e.x) > 250.0f || fabs(p[1] - e.y) > 250.0f || fabs(p[2] - e.z) > 250.0f) continue;
        if (ActorDead(r)) continue;
        g_killEcho.insert(r->refID);
        RunOnRef(r, "Kill");
        LogF("[NPC] our %08X (base %08X) killed: the host's one lies dead there", r->refID, e.base);
    }
}
static void KillLocalLike(const NpcEntry& e) {
    __try { KillLocalLikeRaw(e); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void KillAsOnHost(const NpcEntry& e) {
    if (g_deadRefs.count(e.ref)) return;
    g_deadRefs.insert(e.ref);
    auto ctl = g_npcCtl.find(e.ref);
    if (ctl != g_npcCtl.end()) g_npcCtl.erase(ctl); // no longer driven; it stays where it is
    TESObjectREFR* r = LookupActor(LocalOfHost(e.ref)); // the same actor, or our copy of it
    if (r && !ActorDead(r)) {
        g_killEcho.insert(r->refID);
        RunOnRef(r, "Kill");
        LogF("[NPC] %08X killed here: dead on the host", r->refID);
    }
    if (g_npcHiddenOriginals.count(e.ref)) {
        TESObjectREFR* own = LookupActor(e.ref);
        if (own && !ActorDead(own)) { g_killEcho.insert(own->refID); RunOnRef(own, "Kill"); }
    }
    if ((e.ref >> 24) == 0xFF) KillLocalLike(e); // our own spawn standing for it (maybe hidden)
}

static void ApplyNpcSnapshot(DWORD now, NpcSnapshot& S, bool fromHost) {
    if (fromHost ? g_cfgNpcRole != kNpc_Client : g_cfgNpcRole != kNpc_Host) return;
    static NpcEntry snap[kMaxNpcs];
    int count; unsigned seq; DWORD snapTick; char cell[16];
    UInt32 hostPeer;
    EnterCriticalSection(&g_lock);
    seq = S.seq; count = S.count; snapTick = S.tick; hostPeer = S.peer;
    strcpy_s(cell, S.cell);
    if (seq != S.applied) memcpy(snap, S.entries, count * sizeof(NpcEntry));
    LeaveCriticalSection(&g_lock);
    TESObjectREFR* me = GetPlayerRef();

    if (seq != S.applied) {
        S.applied = seq;
        TESObjectREFR* player = GetPlayerRef();
        char localCell[16];
        GetCellKey(player, localCell);
        int controlled = 0, added = 0;
        if (strcmp(cell, localCell) == 0) {
            for (int i = 0; i < count; ++i) {
                const NpcEntry& e = snap[i];
                if (IsAvatarRef(e.ref)) continue;
                if (fromHost && (e.st & kNpcSt_Dead)) { KillAsOnHost(e); continue; } // v0.22
                if (g_deadRefs.count(e.ref)) {
                    if (!fromHost) continue;
                    // v0.23: alive on the host again (arena opponents, scripts): ours comes back too.
                    g_deadRefs.erase(e.ref);
                    TESObjectREFR* back = LookupActor(LocalOfHost(e.ref));
                    if (back && ActorDead(back)) RunOnRef(back, "Resurrect 1");
                    LogF("[NPC] client: %08X is alive again on the host: %s", e.ref, back ? "resurrected here" : "will be copied");
                }
                if (fromHost && (e.st & kNpcSt_TakenBack)) g_hostKeeps[e.ref] = now; // v0.50
                if (fromHost && g_myClaims.count(e.ref)) {
                    if (!(e.st & kNpcSt_TakenBack)) continue;         // ours for now
                    g_myClaims.erase(e.ref);                          // the host's player hit it: theirs again
                    g_claimHit.erase(e.ref);
                    LogF("[NPC] client: %08X goes back to the host (its player hit it)", e.ref);
                }
                if (!fromHost) {
                    if (TakeBackFresh(e.ref)) continue;               // we took it back: our AI drives it
                    g_claimedByClient[e.ref] = now;
                    TESObjectREFR* own = LookupActor(e.ref);
                    // Busy with our own player (talking, fighting): the host keeps it.
                    if (own && me && NpcBusyWithPlayer(own, me, false)) {
                        // v0.50: and takes it back for good. It stayed a restrained puppet of the client,
                        // so a guard the host's player resisted could not attack.
                        g_takeBack[e.ref] = now;
                        g_claimedByClient.erase(e.ref);
                        auto held = g_npcCtl.find(e.ref);
                        if (held != g_npcCtl.end()) {
                            ReleaseNpc(e.ref);
                            g_npcCtl.erase(held);
                            LogF("[NPC] host: %08X taken back from player %u (it deals with your own player)", e.ref, hostPeer);
                        }
                        continue;
                    }
                }
                TESObjectREFR* r = ResolveHostNpc(e, now, localCell);
                if (!r || IsAvatarRef(r->refID)) continue;
                if (r->typeID == kFormType_ACRE && (HorseOrRider(r) == player || IsAvatarHorse(r->refID))) continue;
                auto existing = g_npcCtl.find(e.ref);
                bool fresh = existing == g_npcCtl.end() || existing->second.local != r->refID;
                NpcCtl& c = g_npcCtl[e.ref];
                if (fresh) {
                    c = {};
                    c.local = r->refID;
                    c.lastX = e.x; c.lastY = e.y; c.lastSampleTick = snapTick;
                    strcpy_s(c.anim, "idle"); strcpy_s(c.candidate, "idle");
                    RunOnRef(r, "SetRestrained 1"); // its own AI stops; the host drives it
                    RunOnRef(r, "PlayGroup Idle 1"); // stop the walk it may have started here
                    c.restrainTick = now;
                    c.st = -1;
                    ++added;
                } else if ((DWORD)(now - c.restrainTick) > 5000) {
                    RunOnRef(r, "SetRestrained 1"); // in case the engine reset it
                    c.restrainTick = now;
                }
                // Movement style from the host samples, with the same 2-sample hysteresis as the player.
                DWORD dt = snapTick - c.lastSampleTick;
                if (!fresh && dt >= 50 && dt < 1000) {
                    double vx = (e.x - c.lastX) * 1000.0 / dt, vy = (e.y - c.lastY) * 1000.0 / dt;
                    const char* anim = ClassifyMovement(vx, vy, e.yaw / 57.29577951308232);
                    if (!c.acting && strcmp(anim, c.candidate) == 0 && strcmp(anim, c.anim) != 0) {
                        strcpy_s(c.anim, anim);
                        char cmd[48];
                        sprintf_s(cmd, "PlayGroup %s 1", AnimGroupFor(anim));
                        RunOnRef(r, cmd);
                    }
                    strcpy_s(c.candidate, anim);
                }
                c.lastX = e.x; c.lastY = e.y; c.lastSampleTick = snapTick;
                c.seenTick = now;
                if (fresh) {
                    c.hx0 = c.hx1 = e.x; c.hy0 = c.hy1 = e.y; c.hz0 = c.hz1 = e.z; c.hyaw0 = c.hyaw1 = e.yaw;
                    c.ht0 = c.ht1 = now;
                } else {
                    c.hx0 = c.hx1; c.hy0 = c.hy1; c.hz0 = c.hz1; c.hyaw0 = c.hyaw1; c.ht0 = c.ht1;
                    c.hx1 = e.x; c.hy1 = e.y; c.hz1 = e.z; c.hyaw1 = e.yaw; c.ht1 = now;
                }
                if (!ApplyNpcCombat(r, c, e, now)) { g_npcCtl.erase(e.ref); continue; } // our player hit it
                double dyaw = fabs(fmod(e.yaw - c.appliedYaw + 540.0, 360.0) - 180.0);
                // Compare with where the NPC really is: if its local AI walked it away
                // while the host's copy stands still, put it back now (not 2 s later).
                float* cur = r->GetPos();
                bool drifted = cur && (fabs(cur[0] - e.x) > 16.0f || fabs(cur[1] - e.y) > 16.0f);
                if (drifted && strcmp(c.anim, "idle") == 0 && (DWORD)(now - c.idleFixTick) > 1000) {
                    RunOnRef(r, "PlayGroup Idle 1"); // it should not be walking
                    c.idleFixTick = now;
                }
                bool moving = fabs(c.hx1 - c.hx0) > 2.0f || fabs(c.hy1 - c.hy0) > 2.0f || fabs(c.hz1 - c.hz0) > 2.0f;
                bool farOff = cur && (fabs(cur[0] - e.x) > 300.0f || fabs(cur[1] - e.y) > 300.0f);
                bool moved = fresh || farOff || (!moving && (drifted || fabs(e.x - c.appliedX) > 2.0f ||
                             fabs(e.y - c.appliedY) > 2.0f || fabs(e.z - c.appliedZ) > 2.0f || dyaw > 3.0 ||
                             (DWORD)(now - c.appliedTick) > 2000));
                if (moved) {
                    MoveRef(r, e.x, e.y, e.z, e.yaw);
                    c.appliedX = e.x; c.appliedY = e.y; c.appliedZ = e.z; c.appliedYaw = e.yaw;
                    c.appliedTick = now;
                }
                ++controlled;
            }
        }
        if (fromHost && strcmp(cell, localCell) == 0 && (DWORD)(now - snapTick) < 3000) HideLocalSpawns(now, hostPeer, cell);
        if (added || (DWORD)(now - g_lastNpcClientLog) > 10000) {
            g_lastNpcClientLog = now;
            if (fromHost) LogF("[NPC] client: %d NPCs driven by the host (%d new), host cell %s, you are in %s", controlled, added, cell, localCell);
            else LogF("[NPC] host: %d NPCs driven by player %u (%d new), their cell %s, you are in %s", controlled, hostPeer, added, cell, localCell);
        }
    }

    // Moving NPCs: placed every tick 100 ms in the past, between the last two host samples.
    static DWORD s_lastInterp = 0;
    if ((DWORD)(now - s_lastInterp) >= g_cfgApplyMs) {
        s_lastInterp = now;
        for (auto it = g_npcCtl.begin(); it != g_npcCtl.end();) {
            TESObjectREFR* ridden = LookupActor(it->second.local);
            if (ridden && ridden->typeID == kFormType_ACRE && HorseOrRider(ridden)) {
                // Somebody (maybe our player) is on this horse: its rider drives it, not the host.
                LogF("[NPC] client: %08X is ridden here: released", it->first);
                ReleaseNpc(it->first);
                it = g_npcCtl.erase(it);
            } else ++it;
        }
        for (auto& kv : g_npcCtl) {
            NpcCtl& c = kv.second;
            if (!c.acting && strcmp(c.anim, "idle") == 0) {
                // Standing still on the host: its own AI must not walk it anywhere here.
                TESObjectREFR* idle = LookupActor(c.local);
                int mf = idle ? FixAvatarMoveFlags(idle, true) : -1;
                if (mf > 0 && (mf & 0x030F) && (DWORD)(now - c.idleFixTick) > 1000) {
                    RunOnRef(idle, "PlayGroup Idle 1");
                    c.idleFixTick = now;
                }
            }
            DWORD span = c.ht1 - c.ht0;
            if (span == 0 || span > 500) continue;
            if (fabs(c.hx1 - c.hx0) <= 2.0f && fabs(c.hy1 - c.hy0) <= 2.0f && fabs(c.hz1 - c.hz0) <= 2.0f) continue;
            double tt = ((double)(LONG)(now - kInterpDelayMs - c.ht0)) / span;
            tt = tt < 0.0 ? 0.0 : (tt > 1.0 ? 1.0 : tt);
            float x = (float)(c.hx0 + (c.hx1 - c.hx0) * tt), y = (float)(c.hy0 + (c.hy1 - c.hy0) * tt);
            float z = (float)(c.hz0 + (c.hz1 - c.hz0) * tt);
            double dyaw = fmod(c.hyaw1 - c.hyaw0 + 540.0, 360.0) - 180.0;
            float yaw = (float)(c.hyaw0 + dyaw * tt);
            if (fabs(x - c.appliedX) < 1.0f && fabs(y - c.appliedY) < 1.0f && fabs(z - c.appliedZ) < 1.0f) continue;
            TESObjectREFR* r = LookupActor(c.local);
            if (!r) continue;
            char cmd[64];
            MoveRef(r, x, y, z, yaw);
            c.appliedX = x; c.appliedY = y; c.appliedZ = z; c.appliedYaw = yaw;
            c.appliedTick = now;
            if (!c.acting && c.anim[0] && (DWORD)(now - c.animCheckTick) >= 500) {
                c.animCheckTick = now;
                if (!IsGroupPlaying(r, AnimGroupCodeFor(c.anim))) {
                    sprintf_s(cmd, "PlayGroup %s 1", AnimGroupFor(c.anim));
                    RunOnRef(r, cmd); // it was sliding: walk again
                }
            }
        }
    }

    // NPCs the host stopped sending (left range, other cell): give them their AI back.
    if ((DWORD)(now - g_lastNpcReleaseCheck) >= 1000) {
        g_lastNpcReleaseCheck = now;
        for (auto it = g_npcCtl.begin(); it != g_npcCtl.end(); ) {
            if ((DWORD)(now - it->second.seenTick) > 6000) { ReleaseNpc(it->first); it = g_npcCtl.erase(it); }
            else ++it;
        }
    }
}

// xOBSE OnDeath handler: arg0 = the actor that died, arg1 = the killer.
static void OnDeathEvent(void* arg0, void* arg1, TESObjectREFR*) {
    auto* target = static_cast<TESObjectREFR*>(arg0);
    if (!target) return;
    UInt32 local = target->refID;
    if (local == 0x14 || IsAvatarRef(local)) return;
    // v0.20: our copy of a host actor dies under the host's ID; spawned actors (FF) are shared
    // by the host only (the IDs are the host's).
    UInt32 id = g_npcHostOf.count(local) ? g_npcHostOf[local] : local;
    if ((local >> 24) == 0xFF && id == local && (g_cfgNpcRole != kNpc_Host || g_knownClones.count(local))) return;
    g_deadRefs.insert(id);
    g_npcCtl.erase(id);
    if (g_killEcho.erase(local)) { LogV("[NPC] %08X died here as on the other PC", id); return; }
    if (g_cfgNpcRole == kNpc_Off || g_socket == INVALID_SOCKET) return;
    char payload[64];
    sprintf_s(payload, "{\"type\":\"npcdead\",\"ref\":\"%08X\"}\n", id);
    bool ok = SendLine(payload);
    auto* killer = static_cast<TESForm*>(arg1);
    LogF("[NPC] %08X died (killer %08X) -> %s", id, killer ? killer->refID : 0, ok ? "sent" : "SEND FAILED");
}

static void TryRegisterDeathHandler() {
    if (g_deathHandlerRegistered || !g_events || !g_events->RegisterEvent) return;
    g_deathHandlerRegistered = g_events->RegisterEvent("OnDeath", OnDeathEvent, nullptr, nullptr, nullptr);
    if (g_deathHandlerRegistered) WriteLog("[NPC] OnDeath handler registered");
}

// v0.24: "Kill" on an actor in the middle of an attack sometimes leaves it alive with a sliver of
// health: a second later it is checked and, if need be, drained and killed again.
static std::map<UInt32, DWORD> g_killVerify;
static void VerifyKills(DWORD now) {
    for (auto it = g_killVerify.begin(); it != g_killVerify.end();) {
        if ((LONG)(now - it->second) < 0) { ++it; continue; }
        TESObjectREFR* r = LookupActor(it->first);
        if (r && !ActorDead(r)) {
            g_killEcho.insert(r->refID);
            ++g_ownDamageDepth;
            RunOnRef(r, "ModAV Health -100000");
            --g_ownDamageDepth;
            RunOnRef(r, "Kill");
            LogF("[NPC] %08X was still alive after Kill: drained and killed again", r->refID);
        }
        it = g_killVerify.erase(it);
    }
}
// v0.36: a death reported while the actor is not loaded here (the players are far apart) is kept and
// applied as soon as the actor is loaded (the other PC's cell comes in, or we walk there).
static std::set<UInt32> g_deadPending;
static void KillReported(TESObjectREFR* victim, UInt32 id, const char* how) {
    g_killEcho.insert(victim->refID);
    g_npcCtl.erase(id);
    g_deadRefs.insert(id);
    RunOnRef(victim, "Kill");
    g_killVerify[victim->refID] = GetTickCount() + 1000; // v0.24: checked again in 1 s
    LogF("[NPC] Kill %08X (%s)", id, how);
}
static void RetryPendingDeaths(DWORD now) {
    static DWORD s_last = 0;
    if (g_deadPending.empty() || (DWORD)(now - s_last) < 2000) return;
    s_last = now;
    for (auto it = g_deadPending.begin(); it != g_deadPending.end();) {
        UInt32 id = *it;
        TESObjectREFR* victim = LookupActor(LocalOfHost(id));
        if (!victim) { ++it; continue; }
        if (!ActorDead(victim)) KillReported(victim, id, "died on the other PC while not loaded here");
        else g_deadRefs.insert(id);
        it = g_deadPending.erase(it);
    }
}
static void ApplyQueuedDeaths() {
    UInt32 pending[64];
    int count;
    EnterCriticalSection(&g_lock);
    count = g_npcDeadQueueCount;
    memcpy(pending, g_npcDeadQueue, count * sizeof(UInt32));
    g_npcDeadQueueCount = 0;
    LeaveCriticalSection(&g_lock);
    for (int i = 0; i < count; ++i) {
        UInt32 id = pending[i];
        if (g_cfgNpcRole == kNpc_Off || g_deadRefs.count(id)) continue;
        TESObjectREFR* victim = LookupActor(LocalOfHost(id));
        if (!victim) {
            g_deadPending.insert(id); // v0.36: applied when it is loaded here
            LogF("[NPC] actor %08X reported dead but not loaded here: remembered (%u pending)", id, (unsigned)g_deadPending.size());
            continue;
        }
        KillReported(victim, id, "died on the other PC");
    }
}

// ---- damage between the two PCs (v0.16)
// xOBSE OnHealthDamage: arg0 = damage (float bits), arg1 = attacker, thisObj = the actor hurt.
// It runs before the damage is applied.
static bool g_damageHandlerRegistered = false;
static std::vector<DamageEvent> g_compensate;   // health to give back (replayed spells)
static std::set<UInt32> g_castNpcs;             // client: NPC copies that replayed a spell
static float g_healPending = 0;                 // damage to give back to our player (client)
static std::map<UInt32, DWORD> g_npcAggroTick;  // host: last StartCombat per NPC

static void OnHealthDamageEvent(void* arg0, void* arg1, TESObjectREFR* target) {
    float dmg;
    memcpy(&dmg, &arg0, sizeof(dmg));
    auto* attacker = static_cast<TESObjectREFR*>(arg1);
    if (!target || !(dmg > 0.0f) || dmg > 100000.0f || g_ownDamageDepth || g_socket == INVALID_SOCKET) return;
    UInt32 id = target->refID;
    UInt32 attackerId = attacker ? attacker->refID : 0;
    char payload[96];
    if (attackerId && (IsAvatarRef(attackerId) ||
                       (g_cfgNpcRole == kNpc_Client && g_castNpcs.count(attackerId) && id != 0x14))) {
        // A spell replayed here by the avatar (or by an NPC copy): only for the show.
        // The real damage is counted on the PC where it was cast; give this one back.
        g_compensate.push_back({id, dmg});
        return;
    }
    if (UInt32 owner = PeerOfAvatar(id)) {
        // The avatar of another player was hurt here: the real player takes the damage.
        sprintf_s(payload, "{\"type\":\"hit\",\"to\":%u,\"dmg\":%.1f}\n", owner, (double)dmg);
        SendLine(payload);
        LogF("[COMBAT] avatar of player %u hit for %.1f by %08X -> sent to that player", owner, (double)dmg, attackerId);
        return;
    }
    UInt32 hostId = HostRefOfLocal(id);
    if (hostId) {
        // An NPC driven by the other PC, hurt by us: that PC applies it to its real one.
        if (attackerId != 0x14) return;
        sprintf_s(payload, "{\"type\":\"npcdmg\",\"ref\":\"%08X\",\"dmg\":%.1f}\n", hostId, (double)dmg);
        SendLine(payload);
        LogF("[COMBAT] you hit %08X for %.1f -> sent to the host", hostId, (double)dmg);
        auto ctl = g_npcCtl.find(hostId);
        if (ctl != g_npcCtl.end()) ctl->second.hpTick = GetTickCount() + 300;
        return;
    }
    if (id == 0x14 && g_cfgNpcRole == kNpc_Client && HostRefOfLocal(attackerId)) {
        // A host-driven NPC hit us here. The host's copy fights our avatar there and that
        // damage reaches us as a "hit": give this one back so it is not counted twice.
        g_healPending += dmg;
    }
}

static void TryRegisterDamageHandler() {
    if (g_damageHandlerRegistered || !g_events || !g_events->RegisterEvent) return;
    g_damageHandlerRegistered = g_events->RegisterEvent("OnHealthDamage", OnHealthDamageEvent, nullptr, nullptr, nullptr);
    if (g_damageHandlerRegistered) WriteLog("[COMBAT] OnHealthDamage handler registered");
}

static void ApplyQueuedDamage(DWORD now) {
    DamageEvent pending[64];
    int count;
    EnterCriticalSection(&g_lock);
    count = g_damageQueueCount;
    memcpy(pending, g_damageQueue, count * sizeof(DamageEvent));
    g_damageQueueCount = 0;
    LeaveCriticalSection(&g_lock);
    TESObjectREFR* player = GetPlayerRef();
    for (int i = 0; i < count; ++i) {
        int amount = (int)(pending[i].dmg + 0.5f);
        if (amount < 1) amount = 1;
        if (pending[i].ref == 0x14) {
            ModStat(player, 0, -amount);
            LogV("[COMBAT] you took %d damage on the other PC (health now %.0f)", amount, (double)ReadHealth(player));
            continue;
        }
        // An NPC we drive was hit by the other player on their PC.
        TESForm* f = kLookupFormByID(pending[i].ref);
        if (!f || (f->typeID != kFormType_ACHR && f->typeID != kFormType_ACRE) || g_deadRefs.count(f->refID)) continue;
        if (g_npcCtl.count(f->refID)) continue; // a puppet here: the other side drives it
        TESObjectREFR* npc = static_cast<TESObjectREFR*>(f);
        float before = ReadHealth(npc);
        ModStat(npc, 0, -amount);
        if (before >= 0 && ReadHealth(npc) >= before) {
            // ModAV2 changed nothing on this actor: the vanilla ModAV then.
            char cmd[48];
            sprintf_s(cmd, "ModAV Health %d", -amount);
            ++g_ownDamageDepth;
            RunOnRef(npc, cmd);
            --g_ownDamageDepth;
            LogF("[COMBAT] ModAV2 had no effect on %08X; used ModAV (health %.0f -> %.0f)", f->refID, (double)before,
                 (double)ReadHealth(npc));
        }
        LogF("[COMBAT] %08X took %d damage from the other player (health now %.0f)", f->refID, amount,
             (double)ReadHealth(npc));
        // It fights back against the avatar of the player who hit it.
        TESObjectREFR* avatar = AvatarOfPeer(pending[i].from);
        if (!avatar) avatar = ResolveAvatar();
        DWORD& last = g_npcAggroTick[f->refID];
        if (avatar && (DWORD)(now - last) > 2000) {
            last = now;
            char cmd[48];
            sprintf_s(cmd, "StartCombat %08X", avatar->refID); // v0.22: the last player who hit it
            RunOnRef(npc, cmd);
        }
    }
    if (!g_compensate.empty()) {
        std::vector<DamageEvent> list;
        list.swap(g_compensate);
        for (auto& c : list) {
            TESForm* f = kLookupFormByID(c.ref);
            if (!f || (f->typeID != kFormType_ACHR && f->typeID != kFormType_ACRE && c.ref != 0x14)) continue;
            int amount = (int)(c.dmg + 0.5f);
            if (amount >= 1) ModStat(static_cast<TESObjectREFR*>(f), 0, amount);
        }
    }
    if (g_healPending >= 1.0f && player) {
        int heal = (int)g_healPending;
        g_healPending -= heal;
        ModStat(player, 0, heal);
    }
}

// ---- spells (v0.17): when a spell reaches its target here, the other PC makes the same
// caster (our avatar there, or the same NPC) cast it at the same target with "Cast", so the
// projectile, the effects on the target and the sounds are the game's own.
// xOBSE OnMagicApply (once per effect): arg0 = magic item, arg1 = caster, thisObj = target.
static bool g_castHandlerRegistered = false;

// Keys: "P" = the sender, "@N" = player N (v0.20, several players), else the host's actor ID.
static bool CastKey(TESObjectREFR* r, bool asCaster, char* out, size_t size) {
    if (r->refID == 0x14) { strcpy_s(out, size, "P"); return true; }
    if (UInt32 owner = PeerOfAvatar(r->refID)) {
        if (asCaster) return false;
        sprintf_s(out, size, "@%u", owner);
        return true;
    }
    if (r->typeID != kFormType_ACHR && r->typeID != kFormType_ACRE) return false;
    if (asCaster && g_cfgNpcRole != kNpc_Host && !g_myClaims.count(r->refID)) return false; // the PC driving the NPC shares its spells
    UInt32 id = r->refID;
    if (g_cfgNpcRole == kNpc_Client) {
        id = HostRefOfLocal(r->refID);
        if (!id) id = (r->refID >> 24) == 0xFF ? 0 : r->refID;
    } else if ((id >> 24) == 0xFF && g_knownClones.count(id)) {
        id = 0;
    }
    if (!id) return false;                                    // spawned here only
    sprintf_s(out, size, "%08X", id);
    return true;
}

// v0.18: sent when the spell is cast (xOBSE OnMagicCast: arg0 = magic item, arg1 = target or
// null for a projectile, thisObj = caster), not when it hits: a fireball that hits nothing
// was never shared. Target "-" = no target (projectile or touch in front of the caster).
static void OnMagicCastEvent(void* arg0, void* arg1, TESObjectREFR* caster) {
    auto* item = static_cast<TESForm*>(arg0);
    auto* target = static_cast<TESObjectREFR*>(arg1);
    if (!item || !caster || g_socket == INVALID_SOCKET || item->typeID != kFormType_Spell) return;
    char casterKey[12], targetKey[12] = "-";
    if (!CastKey(caster, true, casterKey, sizeof(casterKey))) return;
    if (caster->refID == 0x14) EnsureAnnounced(item->refID);
    if (caster->refID == 0x14) { g_lastLocalSpell = item->refID; g_lastLocalSpellTick = GetTickCount(); } // v0.47
    if (target && !CastKey(target, false, targetKey, sizeof(targetKey))) strcpy_s(targetKey, "-");
    static UInt32 s_spell = 0, s_caster = 0;
    static DWORD s_tick = 0;
    DWORD now = GetTickCount();
    if (item->refID == s_spell && caster->refID == s_caster && (DWORD)(now - s_tick) < 200) return;
    s_spell = item->refID; s_caster = caster->refID; s_tick = now;
    char payload[128];
    sprintf_s(payload, "{\"type\":\"cast\",\"caster\":\"%s\",\"spell\":\"%08X\",\"target\":\"%s\"}\n",
              casterKey, item->refID, targetKey);
    SendLine(payload);
    LogF("[SPELL] %s cast %08X on %s -> sent", casterKey, item->refID, targetKey);
}

static void TryRegisterCastHandler() {
    if (g_castHandlerRegistered || !g_events || !g_events->RegisterEvent) return;
    g_castHandlerRegistered = g_events->RegisterEvent("OnMagicCast", OnMagicCastEvent, nullptr, nullptr, nullptr);
    if (g_castHandlerRegistered) WriteLog("[SPELL] OnMagicCast handler registered");
}

static TESObjectREFR* ResolveCastKey(const char* key, bool asCaster, UInt32 sender) {
    if (strcmp(key, "P") == 0) return AvatarOfPeer(sender);                     // the sender = its avatar here
    if (strcmp(key, "A") == 0) return asCaster ? nullptr : GetPlayerRef();      // (before v0.20) = us
    if (key[0] == '@') {
        UInt32 who = (UInt32)strtoul(key + 1, nullptr, 10);
        if (asCaster || !who) return nullptr;
        return who == g_myId ? GetPlayerRef() : AvatarOfPeer(who);
    }
    char* end = nullptr;
    UInt32 id = (UInt32)strtoul(key, &end, 16);
    if (end != key + 8 || !id) return nullptr;
    if (asCaster && !g_npcCtl.count(id)) return nullptr; // only puppets replay the other side's casts
    return LookupActor(g_cfgNpcRole == kNpc_Client ? LocalOfHost(id) : id);
}

static TESObjectREFR* LookupRef(UInt32 id);
static bool RefGone(TESObjectREFR* r);
// Invisible marker used as the target of aimed spells, created once per game (an XMarker copy).
static UInt32 g_aimMarker = 0;
static UInt32 g_aimMarkerPending = 0;
static DWORD g_aimMarkerTick = 0;
static TESObjectREFR* FindNewMarkerRaw(TESObjectCELL* cell) {
    for (TESObjectCELL::ObjectListEntry* e = cell ? &cell->objectList : nullptr; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (r && r->typeID == kFormType_REFR && (r->refID >> 24) == 0xFF && r->baseForm && r->baseForm->refID == 0x3B &&
            !(r->flags & TESForm::kFormFlags_Deleted) && r->refID != g_aimMarker) return r;
    }
    return nullptr;
}
static TESObjectREFR* AimMarker(TESObjectREFR* caster, UInt32 peer) {
    TESObjectREFR* m = g_aimMarker ? LookupRef(g_aimMarker) : nullptr;
    if (m && RefGone(m)) { m = nullptr; g_aimMarker = 0; }
    TESObjectREFR* player = GetPlayerRef();
    if (!m && player) {
        if (g_aimMarkerPending) {
            __try { m = FindNewMarkerRaw(player->parentCell); }
            __except (EXCEPTION_EXECUTE_HANDLER) { m = nullptr; }
            if (m) { g_aimMarker = m->refID; g_aimMarkerPending = 0; LogV("[SPELL] aim marker %08X ready", g_aimMarker); }
            else if ((DWORD)(GetTickCount() - g_aimMarkerTick) > 3000) g_aimMarkerPending = 0;
        }
        if (!m && !g_aimMarkerPending) {
            TESForm* xmarker = kLookupFormByID(0x3B);
            if (!xmarker || xmarker->typeID != kFormType_Stat) return nullptr;
            RunOnRef(player, "PlaceAtMe 3B 1");
            g_aimMarkerPending = 1;
            g_aimMarkerTick = GetTickCount();
            return nullptr;
        }
        if (!m) return nullptr;
    }
    if (!m) return nullptr;
    // Aim: the sender's own yaw and pitch when it is a player, the caster's facing otherwise.
    double yaw = caster->rotZ, pitch = 0;
    PeerState ps;
    EnterCriticalSection(&g_lock);
    for (auto& p : g_peers) if (p.active && p.id == peer && p.hasState) { ps = p; pitch = -1; }
    LeaveCriticalSection(&g_lock);
    if (pitch < 0 && PeerOfAvatar(caster->refID) == peer) {
        yaw = ps.yaw * 0.017453292519943295;
        pitch = ps.pitch * 0.017453292519943295;
    } else pitch = 0;
    float* cp = caster->GetPos();
    double dist = 1500.0;
    float x = (float)(cp[0] + sin(yaw) * cos(pitch) * dist), y = (float)(cp[1] + cos(yaw) * cos(pitch) * dist);
    float z = (float)(cp[2] + 100.0 - sin(pitch) * dist);
    MoveRef(m, x, y, z, 0);
    return m;
}

// True when every effect of the spell has range self (the engine then reports no target).
static bool SpellIsSelfRangeRaw(TESForm* spell) {
    EffectItemList& list = ((MagicItemForm*)spell)->magicItem.list;
    int n = 0;
    for (EffectItemList::Entry* e = &list.effectList; e; e = e->next) {
        if (!e->effectItem) continue;
        ++n;
        if (e->effectItem->range != 0) return false;
    }
    return n > 0;
}
static bool FirstEffectCodeRaw(TESForm* spell, char* out) {
    EffectItemList& list = ((MagicItemForm*)spell)->magicItem.list;
    EffectItem* e = list.effectList.effectItem;
    if (!e) return false;
    memcpy(out, &e->effectCode, 4); // the 4-letter code, e.g. "REHE"
    for (int i = 0; i < 4; ++i) if (!isalnum((unsigned char)out[i])) return false;
    return true;
}
static bool FirstEffectCode(TESForm* spell, char* out) {
    __try { return FirstEffectCodeRaw(spell, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// v0.47: a spell with at least one hostile effect (EffectSetting flag 1, or a hostile script effect).
static bool SpellIsHostileRaw(TESForm* spell) {
    EffectItemList& list = ((MagicItemForm*)spell)->magicItem.list;
    for (EffectItemList::Entry* e = &list.effectList; e; e = e->next) {
        EffectItem* it = e->effectItem;
        if (!it) continue;
        if (it->scriptEffectInfo ? it->scriptEffectInfo->isHostile != 0 : (it->setting && (it->setting->effectFlags & 1)))
            return true;
    }
    return false;
}
static bool SpellIsHostile(TESForm* spell) {
    if (!spell || spell->typeID != kFormType_Spell) return false;
    __try { return SpellIsHostileRaw(spell); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// [PvP] Damage=0: hostile spells replayed here by an avatar, taken off our player while they may land.
struct PvpDispel { UInt32 spell; DWORD until; };
static std::vector<PvpDispel> g_pvpDispel;
static bool SpellIsSelfRange(TESForm* spell) {
    if (!spell || spell->typeID != kFormType_Spell) return false;
    __try { return SpellIsSelfRangeRaw(spell); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---- v0.20 engine casting (Oblivion.exe 1.2.416, found by disassembly)
// MagicCaster::CastMagicItem 0x699190 queues the spell and StartCast (0x5F3E00) plays the cast
// animation and sound; the projectile or the effects are released by the animation key handler,
// which does nothing on a restrained actor (lifeState +0xB0 == 5). So: unrestrain
// (Actor::SetRestrained 0x5E8E60), clear a stale queued spell (HighProcess+0x144, 0x629370), check
// CanCast (0x5F44A0: magicka >= cost, no silence), give the real MagicTarget (virtual at vtable
// +0x124: actor+0x60 or the ref's own), cast, and restrain again ~2.5 s later.
static int EngineCastRaw(TESObjectREFR* a, TESForm* spell, TESObjectREFR* target, bool* wasRestrained, float* costOut) {
    char* proc = *(char**)((char*)a + 0x58);
    if (!proc) return -1;
    UInt32 vt = *(UInt32*)proc;
    if (vt != kVtbl_HighProcess && vt != kVtbl_MiddleHighProcess) return -2;
    if (!ThisStdCall((*(UInt32**)a)[0x164 / 4], a)) return -3;              // Actor::GetAnimData (3D not loaded)
    *wasRestrained = *(UInt32*)((char*)a + 0xB0) == 5;
    if (*wasRestrained) ThisStdCall(0x005E8E60, a, (UInt32)0);                // SetRestrained(false)
    ThisStdCall(0x00629370, proc, (void*)nullptr);                            // queued spell = none
    char* caster = (char*)a + 0x5C;
    char* item = (char*)spell + 0x18;
    void* mt = target ? (void*)ThisStdCall((*(UInt32**)target)[0x124 / 4], target) : nullptr;
    if (!ThisStdCall(0x005F44A0, caster, item, costOut, (UInt32)0)) return -4; // CanCast: magicka / silence
    if (!ThisStdCall(0x00699190, caster, item, mt, (UInt32)0)) return -5;
    int status = *(int*)(caster + 8);
    bool casting = *(UInt8*)(proc + 0x14C) != 0;
    if (status == 5 || status == 6) return -6;
    return casting ? 1 : 2;
}
static int EngineCast(TESObjectREFR* a, TESForm* spell, TESObjectREFR* target, bool* wasRestrained, float* cost) {
    __try { return EngineCastRaw(a, spell, target, wasRestrained, cost); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -9; }
}
static const char* CastResultText(int r) {
    switch (r) {
    case 1: return "casting";
    case 2: return "queued";
    case -1: return "no process"; case -2: return "process too low"; case -3: return "no 3D";
    case -4: return "cannot cast (magicka or silence)"; case -5: return "refused"; case -6: return "busy or flagged";
    }
    return "error";
}

// Actors let free to cast: restrained again once the spell is away.
struct CastRestrain { UInt32 ref; DWORD until; };
static std::vector<CastRestrain> g_castRestrain;
static void UpdateCastRestrain(DWORD now) {
    for (size_t i = 0; i < g_castRestrain.size();) {
        if ((LONG)(now - g_castRestrain[i].until) < 0) { ++i; continue; }
        TESObjectREFR* a = LookupActor(g_castRestrain[i].ref);
        if (a) RunOnRef(a, "SetRestrained 1");
        g_castRestrain.erase(g_castRestrain.begin() + i);
    }
}
static void RestrainLater(UInt32 ref, DWORD when) {
    for (auto& r : g_castRestrain) if (r.ref == ref) { r.until = when; return; }
    g_castRestrain.push_back({ref, when});
}

static void ApplyQueuedCasts() {
    CastEvent pending[32];
    int count;
    EnterCriticalSection(&g_lock);
    count = g_castQueueCount;
    memcpy(pending, g_castQueue, count * sizeof(CastEvent));
    g_castQueueCount = 0;
    LeaveCriticalSection(&g_lock);
    DWORD now = GetTickCount();
    for (int i = 0; i < count; ++i) {
        const CastEvent& c = pending[i];
        TESObjectREFR* caster = ResolveCastKey(c.caster, true, c.peer);
        bool aimed = strcmp(c.target, "-") == 0;
        TESObjectREFR* target = aimed ? caster : ResolveCastKey(c.target, false, c.peer);
        TESForm* spell = kLookupFormByID(MapRemoteForm(c.peer, c.spell));
        if (!caster || !target || !spell || spell->typeID != kFormType_Spell) {
            LogF("[SPELL] cannot replay %08X from %s on %s here (caster %s, target %s)", c.spell, c.caster, c.target,
                 caster ? "ok" : "missing", target ? "ok" : "missing");
            continue;
        }
        if (!IsAvatarRef(caster->refID)) g_castNpcs.insert(caster->refID);
        const char* how = "on its target";
        if (aimed && SpellIsSelfRange(spell)) {
            target = caster;
            how = "on itself";
        } else if (aimed) {
            target = AimMarker(caster, c.peer);
            how = "towards where the player aimed";
            if (!target) { LogF("[SPELL] %08X: no aim marker yet for %08X (retry on the next cast)", caster->refID, c.spell); continue; }
        }
        bool wasRestrained = false;
        float cost = 0;
        int r = EngineCast(caster, spell, target, &wasRestrained, &cost);
        if (r == -4) {
            // Not enough magicka here (the avatar's copy lags behind): top it up and try again.
            ModStat(caster, 1, (int)cost + 50);
            r = EngineCast(caster, spell, target, &wasRestrained, &cost);
        }
        if (r > 0) {
            if (wasRestrained) RestrainLater(caster->refID, now + 2500);
            if (IsAvatarRef(caster->refID)) { g_avatarActTick = now; g_avatarActing = true; }
        } else if (r != -9) {
            // The engine would not cast: the old way, so at least something shows.
            char cmd[64], code[5] = {};
            sprintf_s(cmd, "Cast %08X %08X", spell->refID, target->refID);
            RunOnRef(caster, cmd);
            if (FirstEffectCode(spell, code)) { sprintf_s(cmd, "PlayMagicEffectVisuals %s 2", code); RunOnRef(caster, cmd); }
        }
        if (!g_cfgPvpDamage && IsAvatarRef(caster->refID) && target != caster && SpellIsHostile(spell) && g_pvpDispel.size() < 16)
            g_pvpDispel.push_back({spell->refID, now + 5000}); // v0.47: must not hurt our player
        LogF("[SPELL] %08X casts %08X %s (player %u): %s%s", caster->refID, spell->refID, how, c.peer, CastResultText(r),
             wasRestrained ? ", freed for 2.5 s" : "");
    }
    UpdateCastRestrain(now);
}

// ---------------------------------------------------------------- v0.20 world: time and weather
// Game time lives in Oblivion.esm globals (TESGlobal::data): GameYear 35, GameMonth 36, GameDay 37,
// GameHour 38, GameDaysPassed 39, TimeScale 3A. Whoever is ahead wins (a player who slept, waited
// or fast-travelled moves everybody forward). The weather comes from the host
// (Sky singleton 0x542EA0, current weather at +0x10) and is forced on the others with ForceWeather.
static const struct { UInt32 id; const char* name; } kTimeGlobals[6] = {
    {0x35, "GameYear"}, {0x36, "GameMonth"}, {0x37, "GameDay"}, {0x38, "GameHour"},
    {0x39, "GameDaysPassed"}, {0x3A, "TimeScale"}};
static TESGlobal* g_timeGlobals[6] = {};
static bool g_timeGlobalsChecked = false;
static DWORD g_worldSendTick = 0;
static double g_worldLastTotal = -1;
static unsigned g_worldAppliedVersion = 0;
static UInt32 g_weatherForced = 0;
static DWORD g_weatherTick = 0;

static bool FindTimeGlobals() {
    if (g_timeGlobalsChecked) return g_timeGlobals[3] != nullptr;
    g_timeGlobalsChecked = true;
    for (int i = 0; i < 6; ++i) {
        TESForm* f = kLookupFormByID(kTimeGlobals[i].id);
        TESGlobal* g = f && f->typeID == kFormType_Global ? static_cast<TESGlobal*>(f) : nullptr;
        const char* n = g ? g->name.m_data : nullptr;
        if (!g || (n && _stricmp(n, kTimeGlobals[i].name) != 0)) {
            LogF("[WORLD] global %s (%08X) not found: time sharing off", kTimeGlobals[i].name, kTimeGlobals[i].id);
            g_timeGlobals[3] = nullptr;
            return false;
        }
        g_timeGlobals[i] = g;
    }
    WriteLog("[WORLD] game time globals found: time and weather are shared");
    return true;
}
static double TimeTotal(double daysPassed, double hour) { return floor(daysPassed) * 24.0 + hour; }

typedef void* (__cdecl* _SkyGet)(void);
static UInt32 CurrentWeather() {
    __try {
        char* sky = (char*)((_SkyGet)0x00542EA0)();
        TESForm* w = sky ? *(TESForm**)(sky + 0x10) : nullptr;
        return w ? w->refID : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// The host shares the weather; without a host, the player with the lowest id.
static bool IsWorldAuthority() {
    if (g_cfgNpcRole == kNpc_Host) return true;
    if (g_cfgNpcRole == kNpc_Client) return false;
    bool lowest = g_myId != 0;
    EnterCriticalSection(&g_lock);
    for (auto& p : g_peers) if (p.active && p.id < g_myId) lowest = false;
    LeaveCriticalSection(&g_lock);
    return lowest;
}

static bool SendWorld(DWORD now) {
    if (!g_cfgWorldSync || !FindTimeGlobals()) return true;
    double total = TimeTotal(g_timeGlobals[4]->data, g_timeGlobals[3]->data);
    bool jumped = g_worldLastTotal >= 0 && fabs(total - g_worldLastTotal) > 0.25; // slept, waited, travelled
    if (!jumped && (DWORD)(now - g_worldSendTick) < 5000) { g_worldLastTotal = total; return true; }
    g_worldSendTick = now;
    g_worldLastTotal = total;
    char cell[16];
    GetCellKey(GetPlayerRef(), cell);
    bool auth = IsWorldAuthority();
    char weather[12] = "";
    UInt32 w = auth && cell[0] == 'W' ? CurrentWeather() : 0;
    if (w) sprintf_s(weather, "%08X", w);
    char payload[256];
    sprintf_s(payload, "{\"type\":\"world\",\"h\":%.4f,\"dp\":%.0f,\"d\":%.0f,\"m\":%.0f,\"y\":%.0f,\"ts\":%.2f,"
              "\"w\":\"%s\",\"cell\":\"%s\",\"auth\":%d}\n",
              (double)g_timeGlobals[3]->data, floor((double)g_timeGlobals[4]->data), (double)g_timeGlobals[2]->data,
              (double)g_timeGlobals[1]->data, (double)g_timeGlobals[0]->data, (double)g_timeGlobals[5]->data,
              weather, cell, auth ? 1 : 0);
    if (jumped) LogV("[WORLD] time jumped here: shared at once");
    return SendLine(payload);
}

static bool IsMenuModeSafe();
static void CheckTwoHosts(DWORD now);
static void ApplyWorld(DWORD now) {
    if (!g_cfgWorldSync) return;
    WorldState w;
    EnterCriticalSection(&g_lock);
    w = g_rxWorld;
    LeaveCriticalSection(&g_lock);
    if (!w.version || w.version == g_worldAppliedVersion || !FindTimeGlobals()) return;
    double mine = TimeTotal(g_timeGlobals[4]->data, g_timeGlobals[3]->data);
    double theirs = TimeTotal(w.daysPassed, w.hour);
    g_worldAppliedVersion = w.version;
    if (theirs - mine > 0.1) {
        g_timeGlobals[0]->data = (float)w.year;
        g_timeGlobals[1]->data = (float)w.month;
        g_timeGlobals[2]->data = (float)w.day;
        g_timeGlobals[3]->data = (float)w.hour;
        g_timeGlobals[4]->data = (float)(floor(w.daysPassed) + w.hour / 24.0);
        g_worldLastTotal = theirs; // not a local jump: do not send it back at once
        if (theirs - mine > 1.0) LogF("[WORLD] time from player %u: day %d, %02d:%02d (+%.1f h)", w.peer, w.day,
                                      (int)w.hour, (int)((w.hour - (int)w.hour) * 60), theirs - mine);
    }
    if (!w.authority) return;
    if (w.timeScale > 0 && fabs(g_timeGlobals[5]->data - w.timeScale) > 0.01) {
        g_timeGlobals[5]->data = (float)w.timeScale;
        LogF("[WORLD] time scale %.0f (from the host)", w.timeScale);
    }
    // Weather: only outside, in the same worldspace as the host.
    char cell[16];
    GetCellKey(GetPlayerRef(), cell);
    if (!w.weather || cell[0] != 'W' || strcmp(cell, w.cell) != 0) return;
    TESForm* wf = kLookupFormByID(w.weather);
    if (!wf || wf->typeID != kFormType_Weather) return;
    if (CurrentWeather() == w.weather && g_weatherForced == w.weather) return;
    if (g_weatherForced == w.weather && (DWORD)(now - g_weatherTick) < 30000) return;
    g_weatherForced = w.weather;
    g_weatherTick = now;
    char cmd[48];
    sprintf_s(cmd, "SetWeather %08X 1", w.weather); // smooth transition, kept until released
    if (g_console && g_console->RunScriptLine2) g_console->RunScriptLine2(cmd, nullptr, true);
    LogV("[WORLD] weather %08X from the host", w.weather);
}

static void ReleaseWeather() {
    if (!g_weatherForced) return;
    g_weatherForced = 0;
    if (g_console && g_console->RunScriptLine2) g_console->RunScriptLine2("ReleaseWeatherOverride", nullptr, true);
}

// ---------------------------------------------------------------- v0.20 objects
// Doors and locks, containers (chests, bodies), items picked up or dropped. Found with xOBSE's
// OnActivate (arg0 = what was activated, arg1 = who) and OnActorDrop (arg0 = who, arg1 = item ref).
static bool IsMenuModeSafe() {
    __try { return kIsMenuMode(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ---------------------------------------------------------------- v0.21 engine patches
// 1. The other players' avatars cannot be activated: no dialogue, no pickpocketing. The DialogMenu
//    kept a pointer to the avatar and the game crashed when the avatar was disabled (other player
//    changed cell). TESObjectREFR::Activate 0x4DD260 is thiscall (activator, 0, 0, 1; "ret 0x10");
//    xOBSE hooks it at 0x4DD286, so its first 6 bytes (sub esp, 0x108) are free for a detour.
// 2. Real-time menus: the inventory, stats, magic and map tabs and books no longer freeze the world.
//    Main::Update (0x40D800) gates the world with IsMenuMode (0x578F60): sound pause, time of day,
//    TES update, actor processes, animations, water, sky and scene graph. Those call sites are
//    redirected to WorldMenuMode, which answers "no menu" while only such a menu is on top. Input,
//    the menu code and the player's own update keep the real answer (keys still drive the menu).
static bool SafeWriteBytes(UInt32 addr, const void* src, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect((void*)addr, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy((void*)addr, src, n);
    VirtualProtect((void*)addr, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)addr, n);
    return true;
}
static bool WriteRelCall(UInt32 at, UInt32 target) {
    UInt8 buf[5] = {0xE8};
    *(UInt32*)(buf + 1) = target - (at + 5);
    return SafeWriteBytes(at, buf, 5);
}
static bool __cdecl WorldMenuMode() {
    bool menu = kIsMenuMode();
    if (!menu || !g_cfgRealTimeMenus) return menu;
    int top = kGetTopMenuID();
    // v0.28: with the inventory / stats / magic / map tabs open, the engine reports id 1 (seen in the
    // states sent by the players), not 1002-1023.
    switch (top) {
    case 1: case kMenu_Inventory: case kMenu_Stats: case kMenu_Magic: case kMenu_Map: case kMenu_Book: return false;
    }
    return true;
}
// Called by the Activate detour: true = this reference must ignore the activation.
static bool __cdecl BlockActivation(TESObjectREFR* ref) {
    __try { return ref && IsAvatarRef(ref->refID); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static UInt32 kActivateResume = 0x004DD266; // after "sub esp, 0x108" (not const: read by the asm jmp)
static __declspec(naked) void ActivateDetour() {
    __asm {
        push ecx
        push ecx
        call BlockActivation
        add esp, 4
        pop ecx
        test al, al
        jnz blocked
        sub esp, 0x108
        jmp dword ptr [kActivateResume]
    blocked:
        xor al, al
        ret 0x10
    }
}
// ---- v0.36 NPC lines shared. v0.45: the line itself travels. v0.36 to v0.44 sent the topic and had
// the same NPC say it again on the other PCs (Say / SayTo): silent there, the lines' conditions rarely
// hold for another listener. Every voiced line goes through Actor::Speak (0x5F7310, thiscall: voice
// path, sound**, emotion type, emotion value, text length, set emotion, 2D, background lip load,
// load lip; float duration in ST0; ret 0x24). The hook sends the response's text (response: text +0,
// emotion +8 / +0xC, voice path +0x10; HighProcess: dialogue item +0x250 with its current node at
// item+8, target +0x258, sound slot 0 +0x220) and the voice file's path, when the line is said to our
// player or in our dialogue menu. The text the dialogue menu shows (DialogMenu: dialogText +0x2C,
// speaker +0x60) is watched too, should the hook miss a line. The other PCs draw the text as a
// subtitle (their own HUD tile) and play the voice file on the same NPC when it is loaded there.
struct SpeechOut { UInt32 speaker, emo, emov, conv; char name[48]; char text[404]; char voice[200]; };
static SpeechOut g_speechOut[8];          // under g_lock
static int g_speechOutCount = 0;          // under g_lock
static bool g_replayingVoice = false;     // our own Speak call on this PC must not be sent again
static char g_lastSaidText[404] = "";     // last text queued (under g_lock): the menu watch skips it
static DWORD g_lastSaidTick = 0;
static const UInt32 kVtbl_DialogMenu = 0x00A6B88C;
// The dialogue menu if it exists (g_TileMenuArray 0xB13970: NiTArray, data +4, capacity +8, indexed by
// menu type - 0x3E9; TileMenu::menu +0x44), or null. Call under SEH.
static char* DialogMenuRaw() {
    char** data = *(char***)(0x00B13970 + 4);
    UInt32 cap = *(UInt16*)(0x00B13970 + 8);
    UInt32 idx = (UInt32)kMenu_Dialog - 0x3E9;
    if (!data || cap <= idx) return nullptr;
    char* tileMenu = data[idx];
    char* menu = tileMenu ? *(char**)(tileMenu + 0x44) : nullptr;
    return menu && *(UInt32*)menu == kVtbl_DialogMenu ? menu : nullptr;
}
// The NPC our dialogue menu is open with, or null.
static TESObjectREFR* DialogueSpeakerRaw() {
    if (!kIsMenuMode()) return nullptr;
    int top = kGetTopMenuID();
    if (top != kMenu_Dialog && top != kMenu_Persuasion) return nullptr;
    char* menu = DialogMenuRaw();
    return menu ? *(TESObjectREFR**)(menu + 0x60) : nullptr;
}
static TESObjectREFR* DialogueSpeaker() {
    __try { return DialogueSpeakerRaw(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static void CopyLine(char* out, size_t outSize, const char* in) { // trimmed, control characters as spaces
    while (*in && (unsigned char)*in <= 0x20) ++in;
    size_t n = 0;
    for (; *in && n + 1 < outSize; ++in) out[n++] = (unsigned char)*in < 0x20 ? ' ' : *in;
    while (n && out[n - 1] == ' ') --n;
    out[n] = 0;
}
static void QueueSpeech(TESObjectREFR* actor, const char* text, const char* path, UInt32 emo, UInt32 emov, UInt32 conv) {
    if (!actor || actor->refID == 0x14 || IsAvatarRef(actor->refID)) return;
    static SpeechOut o; // game thread only
    memset(&o, 0, sizeof(o));
    auto it = g_npcHostOf.find(actor->refID); // our copy of a host actor: the host's id travels
    bool mapped = it != g_npcHostOf.end();
    o.speaker = mapped ? it->second : actor->refID;
    // a temporary actor of ours the others do not have: the text alone is useful there (ref 0)
    if (!mapped && (o.speaker >> 24) == 0xFF && g_cfgNpcRole != kNpc_Host) o.speaker = 0;
    o.emo = emo <= 6 ? emo : 0;
    o.emov = emov <= 100 ? emov : 100;
    o.conv = conv ? 1 : 0;
    TESForm* base = actor->baseForm;
    if (base && (base->typeID == kFormType_NPC || base->typeID == kFormType_Creature)) {
        const char* nm = *(const char**)((char*)base + 0xA4); // TESActorBase full name
        if (nm) CopyLine(o.name, sizeof(o.name), nm);
    }
    if (text) CopyLine(o.text, sizeof(o.text), text);
    if (path && strlen(path) < sizeof(o.voice)) strcpy_s(o.voice, path);
    if (!o.text[0] && !o.voice[0]) return;
    EnterCriticalSection(&g_lock);
    if (o.text[0]) { strcpy_s(g_lastSaidText, o.text); g_lastSaidTick = GetTickCount(); }
    if (g_speechOutCount < 8) g_speechOut[g_speechOutCount++] = o;
    LeaveCriticalSection(&g_lock);
}
// The hook only notes the call: the engine writes the line's dialogue item in the process after
// Speak returns (0x62A2AE), so the text is read at the next frame (ResolveSpokenLines). The dialogue
// menu speaks through its own path (0x6018EF, 2D sound, no item in the process): its text is read
// from the menu.
static const char* TileGetStringRaw(Tile* t, UInt32 id);
struct SpokenLine { UInt32 ref, emo, emov, conv; DWORD tick; char path[200]; };
static SpokenLine g_spoken[4];            // under g_lock
static int g_spokenCount = 0;             // under g_lock
static void __cdecl OnActorSpeak(TESObjectREFR* actor, const char* path, void** outSound, UInt32 emo, UInt32 emov) {
    __try {
        if (!g_cfgShareSpeech || g_replayingVoice || !actor || !path || !path[0] || g_socket == INVALID_SOCKET || !g_inGame) return;
        TESObjectREFR* player = reinterpret_cast<TESObjectREFR*>(*kThePlayerAddr);
        if (!player || actor == player || strlen(path) >= sizeof(g_spoken[0].path)) return;
        // The engine calls again when the lip file was loading in the background: one send per line.
        static UInt32 s_lastRef = 0;
        static DWORD s_lastTick = 0;
        static char s_lastPath[200] = "";
        DWORD now = GetTickCount();
        if (actor->refID == s_lastRef && (DWORD)(now - s_lastTick) < 4000 && strcmp(s_lastPath, path) == 0) return;
        s_lastRef = actor->refID; s_lastTick = now;
        strcpy_s(s_lastPath, path);
        UInt32 conv = DialogueSpeakerRaw() == actor ? 1 : 0;
        EnterCriticalSection(&g_lock);
        if (g_spokenCount < 4) {
            SpokenLine& l = g_spoken[g_spokenCount++];
            l.ref = actor->refID; l.emo = emo; l.emov = emov; l.conv = conv; l.tick = now;
            strcpy_s(l.path, path);
        }
        LeaveCriticalSection(&g_lock);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// Game thread, every frame: the lines noted by the hook get their text (the process's dialogue item,
// if its current response has the same voice file) and are queued for the other players when they
// were said to our player or in our dialogue menu.
static void ResolveSpokenLinesRaw() {
    static SpokenLine lines[4]; // game thread only
    int count;
    EnterCriticalSection(&g_lock);
    count = g_spokenCount;
    memcpy(lines, g_spoken, count * sizeof(SpokenLine));
    g_spokenCount = 0;
    LeaveCriticalSection(&g_lock);
    if (!count) return;
    TESObjectREFR* player = reinterpret_cast<TESObjectREFR*>(*kThePlayerAddr);
    DWORD now = GetTickCount();
    for (int i = 0; i < count; ++i) {
        const SpokenLine& l = lines[i];
        TESObjectREFR* actor = LookupActor(l.ref);
        char* proc = actor ? ActorProcessRaw(actor, true) : nullptr;
        if (!proc) continue;
        const char* text = nullptr;
        char* item = *(char**)(proc + 0x250);
        char** node = item ? *(char***)(item + 8) : nullptr;
        char* resp = node ? *node : nullptr;
        const char* respPath = resp ? *(const char**)(resp + 0x10) : nullptr;
        if (respPath && strcmp(respPath, l.path) == 0) text = *(const char**)resp;
        if (!text && (DWORD)(now - l.tick) < 150) { // the item is not written yet: next frame
            EnterCriticalSection(&g_lock);
            if (g_spokenCount < 4) g_spoken[g_spokenCount++] = l;
            LeaveCriticalSection(&g_lock);
            continue;
        }
        bool toPlayer = player && *(TESObjectREFR**)(proc + 0x258) == player;
        if (!toPlayer && !l.conv) continue;
        char menuText[404];
        if (!text && l.conv) {
            char* menu = DialogMenuRaw();
            Tile* tile = menu && *(TESObjectREFR**)(menu + 0x60) == actor ? *(Tile**)(menu + 0x2C) : nullptr;
            const char* raw = tile ? TileGetStringRaw(tile, kTileValue_string) : nullptr;
            if (raw) { CopyLine(menuText, sizeof(menuText), raw); if (menuText[0]) text = menuText; }
        }
        QueueSpeech(actor, text, l.path, l.emo, l.emov, l.conv);
    }
}
static void ResolveSpokenLines() {
    __try { ResolveSpokenLinesRaw(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static UInt32 kSpeakResume = 0x005F7317; // after "push -1; push 0x9C29C9" (read by the asm jmp)
static __declspec(naked) void SpeakDetour() {
    __asm {
        pushad
        push dword ptr [esp + 0x30]    // emotion value (4th argument)
        push dword ptr [esp + 0x30]    // emotion type (3rd, one push further down)
        push dword ptr [esp + 0x30]    // sound** (2nd)
        push dword ptr [esp + 0x30]    // voice path (1st)
        push ecx                       // the actor (this)
        call OnActorSpeak
        add esp, 20
        popad
        push -1
        push 0x009C29C9
        jmp dword ptr [kSpeakResume]
    }
}
// The dialogue menu's text, watched every frame: a text that stayed 350 ms and that the hook did not
// send is sent alone (no voice).
static const char* TileGetStringRaw(Tile* t, UInt32 id) {
    for (Tile::ValueList::Node* n = t ? t->valueList.start : nullptr; n; n = n->next)
        if (n->data && n->data->id == id) return n->data->str.m_data;
    return nullptr;
}
static void PollDialogueTextRaw() {
    static char s_seen[404] = "";
    static DWORD s_seenTick = 0;
    static bool s_pending = false;
    if (!g_cfgShareSpeech || !kIsMenuMode()) { s_seen[0] = 0; s_pending = false; return; }
    if (kGetTopMenuID() != kMenu_Dialog) return; // barter, persuasion... above the dialogue: wait
    char* menu = DialogMenuRaw();
    if (!menu) return;
    Tile* tile = *(Tile**)(menu + 0x2C);
    TESObjectREFR* speaker = *(TESObjectREFR**)(menu + 0x60);
    const char* raw = tile ? TileGetStringRaw(tile, kTileValue_string) : nullptr;
    if (!raw || !speaker) return;
    char cur[404];
    CopyLine(cur, sizeof(cur), raw);
    DWORD now = GetTickCount();
    if (strcmp(cur, s_seen) != 0) { strcpy_s(s_seen, cur); s_seenTick = now; s_pending = cur[0] != 0; return; }
    if (!s_pending || (DWORD)(now - s_seenTick) < 350) return;
    s_pending = false;
    EnterCriticalSection(&g_lock);
    bool hookSent = strcmp(g_lastSaidText, cur) == 0 && (DWORD)(now - g_lastSaidTick) < 8000;
    LeaveCriticalSection(&g_lock);
    if (hookSent) return;
    LogF("[SAY] dialogue menu text not seen by the speech hook: sent as text alone");
    QueueSpeech(speaker, cur, nullptr, 0, 0, 1);
}
static void PollDialogueText() {
    __try { PollDialogueTextRaw(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
// ---- v0.37 difficulty: the slider is PlayerCharacter::gameDifficultyLevel (+0x734, -1..1, xOBSE SDK).
// The host sends it when it changes and every 10 s; the clients write it into their player.
static float ReadDifficulty() {
    __try { PlayerCharacter* pc = *kThePlayerAddr; return pc ? *(float*)((char*)pc + 0x734) : 0.0f; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0.0f; }
}
static bool WriteDifficulty(float v) {
    __try { PlayerCharacter* pc = *kThePlayerAddr; if (!pc) return false; *(float*)((char*)pc + 0x734) = v; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SendDifficulty(DWORD now) {
    static float s_sent = -99.0f;
    static DWORD s_tick = 0;
    if (!g_cfgSyncDifficulty || g_cfgNpcRole != kNpc_Host) return true;
    float v = ReadDifficulty();
    if (!std::isfinite(v) || v < -1.0f || v > 1.0f) return true;
    bool changed = fabsf(v - s_sent) > 0.001f;
    if (!changed && (DWORD)(now - s_tick) < 10000) return true;
    char payload[64];
    sprintf_s(payload, "{\"type\":\"diff\",\"v\":%.3f}\n", (double)v);
    if (!SendLine(payload)) return false;
    if (changed) LogF("[DIFF] your difficulty %.2f sent to the other players", (double)v);
    s_sent = v;
    s_tick = now;
    return true;
}
static void ApplyDifficulty() {
    if (!InterlockedCompareExchange(&g_diffPending, 0, 1)) return;
    EnterCriticalSection(&g_lock);
    float v = g_diffValue;
    LeaveCriticalSection(&g_lock);
    if (!g_cfgSyncDifficulty || g_cfgNpcRole == kNpc_Host) return;
    float cur = ReadDifficulty();
    if (fabsf(cur - v) <= 0.001f) return;
    if (WriteDifficulty(v)) LogF("[DIFF] difficulty set to %.2f like the host (was %.2f)", (double)v, (double)cur);
}
static bool SendSpeech() {
    static SpeechOut out[8]; // game thread only
    int count;
    EnterCriticalSection(&g_lock);
    count = g_speechOutCount;
    memcpy(out, g_speechOut, count * sizeof(SpeechOut));
    g_speechOutCount = 0;
    LeaveCriticalSection(&g_lock);
    for (int i = 0; i < count; ++i) {
        const SpeechOut& o = out[i];
        char nameHex[100], textHex[820], voiceHex[404], payload[1800];
        HexEncode(o.name, nameHex, sizeof(nameHex));
        HexEncode(o.text, textHex, sizeof(textHex));
        HexEncode(o.voice, voiceHex, sizeof(voiceHex));
        sprintf_s(payload, "{\"type\":\"say\",\"ref\":\"%08X\",\"name\":\"%s\",\"text\":\"%s\",\"voice\":\"%s\",\"emo\":%u,\"emov\":%u,\"conv\":%u}\n",
                  o.speaker, nameHex, textHex, voiceHex, o.emo, o.emov, o.conv);
        if (!SendLine(payload)) return false;
        LogF("[SAY] sent to the other players: %s (%08X) \"%.100s\"%s, voice %s", o.name[0] ? o.name : "?", o.speaker, o.text,
             o.conv ? " (dialogue menu)" : "", o.voice[0] ? o.voice : "none");
    }
    return true;
}
static void ShowSubtitle(const char* name, const char* text); // HUD section below
// A voice path received from another PC is a file of the game's folder: relative, no drive, no "..".
static bool VoicePathOk(const char* p) {
    size_t n = strlen(p);
    if (n < 5 || n > 199 || p[0] == '\\' || p[0] == '/' || strstr(p, "..")) return false;
    for (const char* c = p; *c; ++c)
        if ((unsigned char)*c < 0x20 || strchr(":\"<>|?*", *c)) return false;
    return true;
}
// Plays a voice file on an actor with the engine's own Speak (as the engine does for one-off lines:
// sound in the process's slot 0, lip file loaded, emotion set). 0 = played, 1 = no high process,
// 2 = a lip file is still loading for it, 3 = engine error.
static int PlayVoiceOn(TESObjectREFR* actor, const char* path, UInt32 emo, UInt32 emov, UInt32 textLen, float* seconds, void** sound) {
    __try {
        char* proc = ActorProcessRaw(actor, true);
        if (!proc) return 1;
        if (*(UInt8*)(proc + 0x2B8)) return 2;
        UInt32* vt = *(UInt32**)proc;
        ThisStdCall(vt[0x344 / 4], proc, 0); // StopSound(0): the line it was saying stops and is freed
        typedef float (__fastcall* _Speak)(void*, void*, const char*, void**, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32, UInt32);
        g_replayingVoice = true;
        *seconds = ((_Speak)0x005F7310)(actor, nullptr, path, (void**)(proc + 0x220), emo, emov, textLen, 1, 0, 0, 1);
        g_replayingVoice = false;
        *sound = *(void**)(proc + 0x220);
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_replayingVoice = false; return 3; }
}
// The engine frees a line's sound when its own dialogue ends; ours has no dialogue item, so the sound
// is freed here once the line is over (if it is still the one in the slot and no dialogue started).
struct VoiceJob { UInt32 ref; void* sound; DWORD endTick; };
static VoiceJob g_voiceJobs[4] = {};
static void FinishVoiceJobsRaw(DWORD now) {
    for (int i = 0; i < 4; ++i) {
        VoiceJob& j = g_voiceJobs[i];
        if (!j.ref || (int)(now - j.endTick) < 0) continue;
        TESObjectREFR* a = LookupActor(j.ref);
        char* proc = a ? ActorProcessRaw(a, true) : nullptr;
        if (proc && j.sound && *(void**)(proc + 0x220) == j.sound && !*(void**)(proc + 0x250))
            ThisStdCall((*(UInt32**)proc)[0x344 / 4], proc, 0);
        j.ref = 0;
    }
}
static void FinishVoiceJobs(DWORD now) {
    __try { FinishVoiceJobsRaw(now); }
    __except (EXCEPTION_EXECUTE_HANDLER) { memset(g_voiceJobs, 0, sizeof(g_voiceJobs)); }
}
static void ApplyQueuedSpeech() {
    static SayEvent pending[16]; // game thread only
    int count;
    EnterCriticalSection(&g_lock);
    count = g_sayQueueCount;
    memcpy(pending, g_sayQueue, count * sizeof(SayEvent));
    g_sayQueueCount = 0;
    LeaveCriticalSection(&g_lock);
    DWORD now = GetTickCount();
    FinishVoiceJobs(now);
    for (int i = 0; i < count; ++i) {
        const SayEvent& e = pending[i];
        if (!g_cfgShareSpeech) return;
        // An FF id is the host's own actor: known here through our copy, or as it is when we are the host.
        UInt32 local = e.speaker ? LocalOfHost(e.speaker) : 0;
        if (local == e.speaker && (local >> 24) == 0xFF && g_cfgNpcRole != kNpc_Host) local = 0;
        TESObjectREFR* speaker = local ? LookupActor(local) : nullptr;
        bool here = speaker && speaker->niNode && !IsAvatarRef(speaker->refID) && !ActorDead(speaker);
        bool shown = e.text[0] && (g_cfgSubtitles == 2 || (g_cfgSubtitles == 1 && (e.conv || here)));
        if (shown) ShowSubtitle(e.name, e.text);
        char voice[96] = "no voice file";
        if (e.voice[0]) {
            if (!g_cfgVoice) strcpy_s(voice, "voice off");
            else if (!here) strcpy_s(voice, "voice skipped: the NPC is not loaded here");
            else if (!VoicePathOk(e.voice)) strcpy_s(voice, "voice refused: unexpected path");
            else if (DialogueSpeaker() == speaker) strcpy_s(voice, "voice skipped: you are talking to this NPC");
            else {
                float seconds = 0;
                void* sound = nullptr;
                int r = PlayVoiceOn(speaker, e.voice, e.emo, e.emov, (UInt32)strlen(e.text), &seconds, &sound);
                if (r == 0) {
                    sprintf_s(voice, "voice played on %08X (%.1f s, sound %s)", speaker->refID, (double)seconds, sound ? "ok" : "none: file missing here?");
                    if (sound && seconds > 0.0f && seconds < 120.0f) {
                        VoiceJob* job = &g_voiceJobs[0];
                        for (int k = 0; k < 4; ++k) {
                            if (g_voiceJobs[k].ref == speaker->refID || !g_voiceJobs[k].ref) { job = &g_voiceJobs[k]; break; }
                            if ((int)(g_voiceJobs[k].endTick - job->endTick) < 0) job = &g_voiceJobs[k];
                        }
                        job->ref = speaker->refID; job->sound = sound; job->endTick = now + (DWORD)(seconds * 1000.0f) + 500;
                    }
                }
                else if (r == 1) strcpy_s(voice, "voice skipped: the NPC is too far to speak");
                else if (r == 2) strcpy_s(voice, "voice skipped: the NPC is loading another line");
                else { g_cfgVoice = false; strcpy_s(voice, "voice failed (engine error): voice off until the game restarts"); }
            }
        }
        LogF("[SAY] player %u's conversation: %s%s\"%.100s\" -> %s; %s", e.peer, e.name, e.name[0] ? ": " : "", e.text,
             shown ? "subtitle shown" : (!e.text[0] ? "no text" : (g_cfgSubtitles ? "subtitle not shown (NPC not loaded here)" : "subtitles off")), voice);
    }
}

// ---- v0.47 [PvP]: players and each other
// Actor vtable (SDK GameObjects.h): 0x88 ApplyDamage(float health, float fatigue, Actor* attacker)
// = 0x5E58F0 (ret 0xC; melee and fall damage, not spells), 0x90 OnAlarmAttack(Actor* victim, arg)
// = 0x610930 (ret 8; "this" attacked the victim: alarm, bounty, guards). The slots of the
// PlayerCharacter (0xA73A0C) and Character (0xA6FC9C) vtables are redirected, only when an option
// asks for it. Everything that is not player against player goes to the game's function untouched.
static const UInt32 kVtblPlayer = 0x00A73A0C, kVtblCharacter = 0x00A6FC9C;
typedef void (__thiscall* ApplyDamageFn)(void* self, float health, float fatigue, void* attacker);
typedef void (__thiscall* AlarmAttackFn)(void* self, void* victim, UInt32 arg);
static ApplyDamageFn g_origDamagePlayer = nullptr, g_origDamageNpc = nullptr;
static AlarmAttackFn g_origAlarmPlayer = nullptr;
static int g_pvpBlocked = 0;       // hits that had no effect since the last log line
static int g_pvpAlarmsSkipped = 0; // alarms not raised since the last log line
static UInt32 FormIdOf(void* form) {
    __try { return form ? static_cast<TESForm*>(form)->refID : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// Our player is hit: nothing happens when the attacker is another player's avatar.
static void __fastcall DamagePlayerHook(void* self, void*, float health, float fatigue, void* attacker) {
    if (!g_cfgPvpDamage && attacker && IsAvatarRef(FormIdOf(attacker))) { ++g_pvpBlocked; return; }
    g_origDamagePlayer(self, health, fatigue, attacker);
}
// An NPC is hit: nothing happens when it is an avatar and the attacker is our player.
static void __fastcall DamageNpcHook(void* self, void*, float health, float fatigue, void* attacker) {
    if (attacker && FormIdOf(attacker) == 0x14) {
        UInt32 id = FormIdOf(self);
        if (id && IsAvatarRef(id)) {
            g_pvpHitAvatar = id;
            g_pvpHitTick = GetTickCount();
            if (!g_cfgPvpDamage) { ++g_pvpBlocked; return; }
        }
    }
    g_origDamageNpc(self, health, fatigue, attacker);
}
// Our player attacked someone: no alarm when it is another player's avatar.
static void __fastcall AlarmPlayerHook(void* self, void*, void* victim, UInt32 arg) {
    UInt32 id = FormIdOf(victim);
    if (id && IsAvatarRef(id)) {
        g_pvpHitAvatar = id;
        g_pvpHitTick = GetTickCount();
        if (!g_cfgPvpDamage) g_pvpDispelAvatar = id; // a spell of ours landed on it: taken off at the next tick
        if (!g_cfgPvpCrime) { ++g_pvpAlarmsSkipped; return; }
    }
    g_origAlarmPlayer(self, victim, arg);
}
static bool SafeWriteBytes(UInt32 addr, const void* src, size_t n);
static bool HookVtable(UInt32 vtbl, int index, void* hook, void** orig, UInt32 expected) {
    UInt32 slot = vtbl + index * 4;
    UInt32 cur = 0;
    __try { cur = *(const UInt32*)slot; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (cur != expected) return false; // another exe, or another mod already redirected the slot
    *orig = (void*)(uintptr_t)cur;
    UInt32 target = (UInt32)(uintptr_t)hook;
    if (!SafeWriteBytes(slot, &target, 4)) { *orig = nullptr; return false; }
    return true;
}
// v0.51: avatars do not track heads. Actor::UpdateHeadTracking (0x603500, thiscall, one float, ret 4)
// has a single caller (0x6043D5). For an avatar the call is skipped and the head-tracking flag of its
// animation data (+0x1D5, cleared by the engine itself when nobody is to be looked at) stays off: the
// head of the other player's avatar turned towards us while its body was turned by the network, and
// it jittered.
static const UInt32 kHeadTrackCall = 0x006043D5, kHeadTrackFn = 0x00603500;
static bool HeadTrackOffRaw(void* self) {
    if (!IsAvatarRef(static_cast<TESObjectREFR*>(self)->refID)) return false;
    char* anim = ((char* (__thiscall*)(void*))0x005E12B0)(self); // the actor's animation data
    if (anim) anim[0x1D5] = 0;
    return true;
}
static bool HeadTrackOff(void* self) {
    __try { return self && HeadTrackOffRaw(self); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void __fastcall HeadTrackHook(void* self, void*, float dt) {
    if (HeadTrackOff(self)) return;
    ((void (__thiscall*)(void*, float))kHeadTrackFn)(self, dt);
}
static void InstallHeadTrackHook() {
    const UInt8* at = (const UInt8*)kHeadTrackCall;
    if (at[0] != 0xE8 || *(const SInt32*)(at + 1) != (SInt32)(kHeadTrackFn - (kHeadTrackCall + 5))) {
        WriteLog("[PATCH] head tracking call is not the expected one (another mod?); avatars keep head tracking");
        return;
    }
    UInt8 buf[5] = {0xE8, 0, 0, 0, 0};
    *(SInt32*)(buf + 1) = (SInt32)((UInt32)(uintptr_t)HeadTrackHook - (kHeadTrackCall + 5));
    WriteLog(SafeWriteBytes(kHeadTrackCall, buf, 5) ? "[PATCH] avatars do not turn their head towards people"
                                                    : "[PATCH] could not patch head tracking");
}
// ---- v0.54 [Coop] SneakPastPlayers: the other players' avatars never detect our player. An avatar
// is an NPC of this game, so it noticed a sneaking player like any NPC would and the sneak eye opened
// next to a teammate. The detection code of this exe could not be read when this was written, so
// two layers are used:
// 1. HighProcess::SetDetected (slot 0x2A of the process vtable, xOBSE GameProcess.h; thiscall
//    detected actor, state, line of sight, level) goes through a hook that only rewrites its
//    arguments (Lost, no line of sight, -100) when the detecting process is an avatar's and the
//    detected actor is our player, then jumps to the game's function. The hook pops nothing itself,
//    so it does not depend on the argument count. The vtable is read from an avatar's high process.
// 2. Every tick, our player's entry in the avatars' detection lists (HighProcess +0x18C, entries
//    {actor, state +4, line of sight +8, level +0xC}) is set back to Lost.
static const int kSetDetectedSlot = 0x2A;
static void* volatile g_avatarProcs[kMaxPeers + 1] = {};
static void* volatile g_playerObj = nullptr;
static UInt32 g_origSetDetected = 0;
static int g_detectHookState = 0;            // 0 not tried, 1 installed, -1 not possible
static volatile LONG g_detectRewrites = 0;   // detections of our player by an avatar undone (hook)
static int g_detectSweeps = 0;               // the same, by the tick
static volatile DWORD g_avatarProcsTick = 0;  // the list is trusted for a second only (not connected: stale)
static bool __stdcall AvatarBlindTo(void* proc, void* detected) {
    if (!detected || detected != g_playerObj || !proc) return false;
    if ((DWORD)(GetTickCount() - g_avatarProcsTick) > 1000) return false;
    for (int i = 0; i <= kMaxPeers; ++i)
        if (g_avatarProcs[i] == proc) { InterlockedIncrement(&g_detectRewrites); return true; }
    return false;
}
static __declspec(naked) void SetDetectedHook() {
    __asm {
        push ecx                    // the detecting process
        push dword ptr [esp + 8]    // arg 1: the detected actor
        push ecx
        call AvatarBlindTo          // stdcall (proc, detected)
        pop ecx
        test al, al
        jz to_game
        mov dword ptr [esp + 8], 0             // state: Lost
        mov dword ptr [esp + 12], 0            // no line of sight
        mov dword ptr [esp + 16], 0xFFFFFF9C   // level -100
    to_game:
        jmp dword ptr [g_origSetDetected]
    }
}
static bool SafeWriteBytes(UInt32 addr, const void* src, size_t n);
static void InstallDetectHookFrom(void* proc) {
    if (g_detectHookState) return;
    g_detectHookState = -1;
    UInt32 vt = 0, cur = 0;
    __try { vt = *(UInt32*)proc; cur = *(UInt32*)(vt + kSetDetectedSlot * 4); }
    __except (EXCEPTION_EXECUTE_HANDLER) { WriteLog("[SNEAK] process vtable unreadable: only the tick keeps avatars from detecting you"); return; }
    if (vt < 0x00A00000 || vt > 0x00B40000 || cur < 0x00401000 || cur > 0x00A40000) {
        LogF("[SNEAK] process vtable %08X slot %X is %08X, not in the game's code: only the tick keeps avatars from detecting you",
             vt, kSetDetectedSlot, cur);
        return;
    }
    g_origSetDetected = cur;
    UInt32 target = (UInt32)(uintptr_t)SetDetectedHook;
    if (!SafeWriteBytes(vt + kSetDetectedSlot * 4, &target, 4)) {
        WriteLog("[SNEAK] could not redirect SetDetected: only the tick keeps avatars from detecting you");
        return;
    }
    g_detectHookState = 1;
    LogF("[PATCH] the other players' avatars never detect you (process vtable %08X, SetDetected %08X)", vt, cur);
}
static void ForgetPlayerRaw(void* proc, void* player) {
    UInt32* vt = *(UInt32**)proc;
    if (((UInt32 (__thiscall*)(void*))vt[2])(proc) != 0) return; // not a high process: no detection list
    if (g_detectHookState == 0) InstallDetectHookFrom(proc);
    for (RawNode* n = *(RawNode**)((char*)proc + 0x18C); n; n = n->next) {
        char* d = (char*)n->item;
        if (!d || *(void**)d != player) continue;
        if (d[4] != 0 || d[8] != 0) ++g_detectSweeps;
        d[4] = 0;                       // Lost
        d[8] = 0;                       // no line of sight
        *(SInt32*)(d + 0xC) = -100;
    }
}
static void UpdateAvatarDetection(DWORD now) {
    if (!g_cfgSneakPastPlayers) return;
    TESObjectREFR* player = GetPlayerRef();
    g_playerObj = player;
    for (int i = 0; i <= kMaxPeers; ++i) {
        UInt32 id = i < kMaxPeers ? (g_slots[i].used ? SlotAvatarId(i) : 0) : g_boundActorRef;
        TESObjectREFR* a = id ? LookupActor(id) : nullptr;
        void* proc = nullptr;
        __try {
            if (a && a->niNode) proc = *(void**)((char*)a + 0x58); // MobileObject::process
            if (proc && player) ForgetPlayerRaw(proc, player);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { proc = nullptr; }
        g_avatarProcs[i] = proc;
    }
    g_avatarProcsTick = now;
    static DWORD s_log = 0;
    LONG hooked = g_detectRewrites;
    if ((hooked || g_detectSweeps) && (DWORD)(now - s_log) > 30000) {
        s_log = now;
        LogV("[SNEAK] avatars kept from detecting you: %ld times in the game's code, %d times by the tick", hooked, g_detectSweeps);
        InterlockedExchange(&g_detectRewrites, 0);
        g_detectSweeps = 0;
    }
}

static void InstallPvpHooks() {
    if (!g_cfgPvpDamage) {
        bool a = HookVtable(kVtblPlayer, 0x88, DamagePlayerHook, (void**)&g_origDamagePlayer, 0x005E58F0);
        bool b = HookVtable(kVtblCharacter, 0x88, DamageNpcHook, (void**)&g_origDamageNpc, 0x005E58F0);
        WriteLog(a && b ? "[PATCH] players cannot hurt each other ([PvP] Damage=0)"
                        : "[PATCH] damage function not where expected; [PvP] Damage=0 does not cover weapon hits");
    }
    if (!g_cfgPvpCrime || !g_cfgPvpDamage) {
        bool c = HookVtable(kVtblPlayer, 0x90, AlarmPlayerHook, (void**)&g_origAlarmPlayer, 0x00610930);
        if (!g_cfgPvpCrime)
            WriteLog(c ? "[PATCH] hitting another player is not a crime ([PvP] Crime=0)"
                       : "[PATCH] alarm function not where expected; [PvP] Crime=0 ignored");
    }
}
// Every tick while connected: what the hooks left for the game thread, and two safety nets.
static void UpdatePvp(DWORD now) {
    static DWORD s_logTick = 0, s_dispelTick = 0, s_crimeTick = 0;
    static int s_crimeGold = -1;
    if ((g_pvpBlocked || g_pvpAlarmsSkipped) && (DWORD)(now - s_logTick) > 5000) {
        s_logTick = now;
        LogF("[PVP] between players: %d hits had no effect, %d alarms not raised", g_pvpBlocked, g_pvpAlarmsSkipped);
        g_pvpBlocked = 0;
        g_pvpAlarmsSkipped = 0;
    }
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return;
    if (!g_cfgPvpDamage) {
        // Our hostile spell landed on an avatar: taken off it (the stats sync gives the health back).
        if (g_pvpDispelAvatar) {
            TESObjectREFR* a = LookupActor(g_pvpDispelAvatar);
            g_pvpDispelAvatar = 0;
            if (a && g_lastLocalSpell && (DWORD)(now - g_lastLocalSpellTick) < 8000) {
                char cmd[32];
                sprintf_s(cmd, "Dispel %08X", g_lastLocalSpell);
                RunOnRef(a, cmd);
            }
        }
        // Hostile spells replayed here by an avatar: taken off our player while they may land.
        if (!g_pvpDispel.empty() && (DWORD)(now - s_dispelTick) >= 100) {
            s_dispelTick = now;
            for (size_t i = 0; i < g_pvpDispel.size();) {
                if ((int)(g_pvpDispel[i].until - now) <= 0) { g_pvpDispel.erase(g_pvpDispel.begin() + i); continue; }
                char cmd[32];
                sprintf_s(cmd, "Dispel %08X", g_pvpDispel[i].spell);
                RunOnRef(player, cmd);
                ++i;
            }
        }
    }
    // Safety net of Crime=0: a bounty that still rose right after we attacked another player.
    if (!g_cfgPvpCrime && (DWORD)(now - s_crimeTick) >= 250) {
        s_crimeTick = now;
        int gold = (int)EvalCondition("GetCrimeGold", player, -1);
        if (gold < 0) return;
        bool recent = g_pvpHitTick && (DWORD)(now - g_pvpHitTick) < 3000;
        if (recent && s_crimeGold >= 0 && gold > s_crimeGold) {
            char cmd[48];
            sprintf_s(cmd, "SetCrimeGold %d", s_crimeGold);
            RunOnRef(player, cmd);
            LogF("[PVP] bounty put back to %d gold (it rose to %d after you hit another player)", s_crimeGold, gold);
        } else if (!recent || gold < s_crimeGold || s_crimeGold < 0) {
            s_crimeGold = gold;
        }
    }
}

// ---- v0.49 [Coop] Revive
// Actor::Kill (0x6005F0, "push ebp; mov ebp, esp; and esp, -16", ret 8) is detoured. When our player
// would die while another player can help, the call is swallowed: the health goes back to a quarter
// with the engine's own calls (actor vtable +0x288 reads an actor value, +0x2A4 changes it, as Kill
// itself does for essential actors) and the player gets the game's own paralysis ability
// MS10ParalyzeAbility (0003C965): the player falls and lies there, which the game handles for
// players as for any paralysis spell. A revive removes the ability and the game gets the player up.
// v0.48 used the knock-out of essential actors (DeadState 6): the game never gets a player up from
// it. First test: revived, health back, but still lying with the camera in the ground.
static const UInt32 kDownSpell = 0x0003C965;
static bool g_reviveArmed = false;     // another player is there and can help
static bool g_reviveHooked = false;
static volatile LONG g_downPending = 0; // the detour saved our player: the tick puts them down
static bool g_downCleanPending = true;  // after a load: no paralysis left over from a save
static __declspec(naked) void KillTrampoline() {
    __asm {
        push ebp
        mov ebp, esp
        and esp, 0xFFFFFFF0
        mov eax, 0x006005F6
        jmp eax
    }
}
typedef void (__thiscall* KillFn)(void* self, UInt32 a1, UInt32 a2);
static bool SaveFromDeathRaw(void* self) {
    UInt32* vt = *(UInt32**)self;
    float cur = ((float (__thiscall*)(void*, UInt32))vt[0x288 / 4])(self, 8);
    int base = ((int (__thiscall*)(void*, UInt32))0x005F1910)(self, 8);
    float want = base > 0 ? (float)base * 0.25f : 10.0f;
    if (want < 5.0f) want = 5.0f;
    if (cur < want) ((void (__thiscall*)(void*, UInt32, float, UInt32))vt[0x2A4 / 4])(self, 8, want - cur, 0);
    return true;
}
static bool SaveFromDeath(void* self) {
    __try { return SaveFromDeathRaw(self); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void __fastcall KillHook(void* self, void*, UInt32 a1, UInt32 a2) {
    if (g_reviveArmed && self && self == (void*)GetPlayerRef() && SaveFromDeath(self)) {
        InterlockedExchange(&g_downPending, 1);
        return; // not killed: down, until another player helps or the time runs out
    }
    ((KillFn)KillTrampoline)(self, a1, a2);
}
static void InstallReviveHook() {
    if (!g_cfgRevive) return;
    static const UInt8 kKillPrologue[6] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0};
    if (memcmp((const void*)0x006005F0, kKillPrologue, 6) != 0) {
        WriteLog("[PATCH] Kill prologue is not the expected one (another mod patches it?); [Coop] Revive is off");
        return;
    }
    UInt8 buf[6] = {0xE9, 0, 0, 0, 0, 0x90};
    *(UInt32*)(buf + 1) = (UInt32)(uintptr_t)KillHook - (0x006005F0 + 5);
    g_reviveHooked = SafeWriteBytes(0x006005F0, buf, 6);
    WriteLog(g_reviveHooked ? "[PATCH] a player who would die goes down and can be revived ([Coop] Revive)"
                            : "[PATCH] could not write the Kill detour; [Coop] Revive is off");
}
static void DownSpell(TESObjectREFR* player, bool on) {
    char cmd[40];
    sprintf_s(cmd, "%s %08X", on ? "AddSpellNS" : "RemoveSpellNS", kDownSpell);
    RunOnRef(player, cmd);
}
static int OtherPlayers(UInt32* ids, int max) {
    int n = 0;
    EnterCriticalSection(&g_lock);
    for (auto& q : g_peers) if (q.active && n < max) ids[n++] = q.id;
    LeaveCriticalSection(&g_lock);
    return n;
}
// A name that is safe inside a console Message "..." line.
static void PlayerNameOf(UInt32 id, char* out, size_t size) {
    char raw[32] = "";
    EnterCriticalSection(&g_lock);
    for (auto& q : g_peers) if (q.active && q.id == id) strcpy_s(raw, q.name);
    LeaveCriticalSection(&g_lock);
    size_t n = 0;
    for (const char* c = raw; *c && n + 1 < size && n < 24; ++c)
        if (isalnum((unsigned char)*c) || *c == ' ' || *c == '-' || *c == '_' || *c == '.') out[n++] = *c;
    out[n] = 0;
    if (!n) sprintf_s(out, size, "Player %u", id);
}
static DWORD g_downSince = 0, g_downNoteTick = 0, g_downSpellTick = 0;
static bool g_downGaveUp = false;      // the time ran out: the game's own death follows
static void CoopReset() {              // another save was loaded
    g_localDown = false;
    g_downGaveUp = false;
    g_downCleanPending = true;
    InterlockedExchange(&g_downPending, 0);
    InterlockedExchange(&g_reviveBy, 0);
}
// In game, connected or not: a save made while down must not leave the player paralysed.
static void CoopAfterLoad() {
    if (!g_downCleanPending) return;
    g_downCleanPending = false;
    TESObjectREFR* player = GetPlayerRef();
    if (player && !g_localDown) DownSpell(player, false);
}
static void CoopOffline() {            // not connected any more: nobody can help
    g_reviveArmed = false;
    InterlockedExchange(&g_downPending, 0);
    if (!g_localDown) return;
    g_localDown = false;
    TESObjectREFR* player = GetPlayerRef();
    if (player) DownSpell(player, false);
    LogF("[REVIVE] connection lost while down: you get up");
}
static void UpdateDowned(DWORD now) {
    TESObjectREFR* player = GetPlayerRef();
    if (!player || !g_reviveHooked) return;
    UInt32 ids[kMaxPeers];
    int others = OtherPlayers(ids, kMaxPeers);
    g_reviveArmed = g_cfgRevive && others > 0 && !g_downGaveUp && InterlockedCompareExchange(&g_serverSigs, 0, 0);
    LONG pending = InterlockedExchange(&g_downPending, 0);
    char text[160];
    if (!g_localDown) {
        if (!pending) return;
        g_localDown = true;
        g_downSince = g_downNoteTick = g_downSpellTick = now;
        InterlockedExchange(&g_reviveBy, 0);
        DownSpell(player, true);
        sprintf_s(text, "You are down. Another player can revive you by standing next to you. %d seconds.", g_cfgReviveTime);
        ShowInGameMessage(text);
        LogF("[REVIVE] you are down: %d s for another player to help", g_cfgReviveTime);
        return;
    }
    LONG by = InterlockedExchange(&g_reviveBy, 0);
    if (by) {
        char who[40];
        PlayerNameOf((UInt32)by, who, sizeof(who));
        DownSpell(player, false); // the paralysis ends: the game gets us up
        g_localDown = false;
        sprintf_s(text, "%s revived you.", who);
        ShowInGameMessage(text);
        LogF("[REVIVE] revived by player %d", (int)by);
        return;
    }
    int left = g_cfgReviveTime - (int)((DWORD)(now - g_downSince) / 1000);
    if (others == 0 || left <= 0) {
        g_localDown = false;
        g_downGaveUp = true;   // until the next load
        g_reviveArmed = false; // the detour lets the next Kill through
        DownSpell(player, false);
        ShowInGameMessage(others == 0 ? "Nobody is left to revive you." : "Nobody revived you in time.");
        LogF("[REVIVE] %s: the game's own death follows", others == 0 ? "no other player is connected" : "time is up");
        RunOnRef(player, "Kill");
        return;
    }
    if ((DWORD)(now - g_downSpellTick) >= 3000) { // still paralysed, whatever removed it
        g_downSpellTick = now;
        DownSpell(player, true);
    }
    if ((DWORD)(now - g_downNoteTick) >= 10000) {
        g_downNoteTick = now;
        sprintf_s(text, "Down: %d seconds left to be revived.", left);
        ShowInGameMessage(text);
    }
}

// ---- v0.48 [Coop] WaitAgree: waiting and sleeping move everybody's clock (the time is shared), so
// they need the others' agreement. The sleep/wait menu (0x3F4) of a player who has no agreement is
// closed and the others are asked; a player who was asked agrees by opening their own wait menu.
static void CloseAllMenusSafe() {
    __try { ((void (__cdecl*)(void))0x00579770)(); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void UpdateWaitAgree(DWORD now) {
    static DWORD s_askTick = 0, s_allowedUntil = 0, s_peerAskTick = 0, s_closeTick = 0;
    static bool s_usingAgreement = false; // the wait menu is open under an agreement
    static UInt32 s_peerAsk = 0;
    static std::set<UInt32> s_oks;
    LONG ask = InterlockedExchange(&g_waitAskFrom, 0);
    LONG ok = InterlockedExchange(&g_waitOkFrom, 0);
    if (!g_cfgWaitAgree) return;
    if (!InterlockedCompareExchange(&g_serverSigs, 0, 0)) {
        static bool s_told = false;
        if (!s_told && (g_cfgRevive || g_cfgWaitAgree)) {
            s_told = true;
            ShowInGameMessage("OblivionLAN: the server is older than 0.48. Revive and wait agreement are off until the host restarts it.");
        }
        return;
    }
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return;
    UInt32 ids[kMaxPeers];
    int others = OtherPlayers(ids, kMaxPeers);
    char who[40], text[200];
    if (ask) {
        s_peerAsk = (UInt32)ask;
        s_peerAskTick = now;
        PlayerNameOf(s_peerAsk, who, sizeof(who));
        sprintf_s(text, "%s wants to wait or sleep. Open your wait menu within 30 seconds to agree.", who);
        ShowInGameMessage(text);
        LogF("[WAIT] player %u asks to wait or sleep", s_peerAsk);
    }
    if (ok && s_askTick && (DWORD)(now - s_askTick) < 45000) {
        s_oks.insert((UInt32)ok);
        bool all = others > 0;
        for (int i = 0; i < others; ++i) if (!s_oks.count(ids[i])) all = false;
        PlayerNameOf((UInt32)ok, who, sizeof(who));
        if (all) {
            s_allowedUntil = now + 60000;
            ShowInGameMessage("Everybody agreed. You can wait or sleep now, for one minute.");
        } else {
            sprintf_s(text, "%s agreed. Still waiting for the others.", who);
            ShowInGameMessage(text);
        }
        LogF("[WAIT] player %d agreed%s", (int)ok, all ? ": you may wait or sleep for 60 s" : "");
    }
    bool waitMenu = TopMenuSafe() == 0x3F4;
    if (!waitMenu) {
        if (s_usingAgreement) { s_usingAgreement = false; s_allowedUntil = 0; } // one wait per agreement
        return;
    }
    if (others == 0) return;
    if (s_usingAgreement) return;                                   // however long the wait takes
    if (s_allowedUntil && (int)(s_allowedUntil - now) > 0) { s_usingAgreement = true; return; }
    if ((DWORD)(now - s_closeTick) < 400) return;                  // the menu we closed is still going away
    s_closeTick = now;
    CloseAllMenusSafe();
    if (s_peerAsk && (DWORD)(now - s_peerAskTick) < 30000) {
        char payload[64];
        sprintf_s(payload, "{\"type\":\"sig\",\"k\":\"waitok\",\"to\":%u}\n", s_peerAsk);
        SendLine(payload);
        PlayerNameOf(s_peerAsk, who, sizeof(who));
        sprintf_s(text, "You agreed. %s can wait or sleep now; your clock follows.", who);
        ShowInGameMessage(text);
        LogF("[WAIT] you agreed to player %u", s_peerAsk);
        s_peerAsk = 0;
        return;
    }
    if (!s_askTick || (DWORD)(now - s_askTick) > 3000) {
        s_askTick = now;
        s_oks.clear();
        SendLine("{\"type\":\"sig\",\"k\":\"waitask\",\"to\":0}\n");
        ShowInGameMessage("The other players were asked. You can wait or sleep once they agree.");
        LogF("[WAIT] you asked the other players to wait or sleep");
    }
}

static void InstallEnginePatches() {
    // v0.31: WinMain (0x40E386) looks for a window of the game's class (FindWindowA) and, if one exists,
    // brings it to the front and quits: "je" at 0x40E3A3 skipped -> a second copy may run (windowed).
    if (g_cfgSecondInstance) {
        const UInt8* p = (const UInt8*)0x0040E3A3;
        if (p[0] == 0x74 && p[1] == 0x0C) {
            UInt8 jmp[2] = {0xEB, 0x0C};
            if (SafeWriteBytes(0x0040E3A3, jmp, 2)) WriteLog("[PATCH] a second Oblivion window may run on this PC (AllowSecondInstance=1)");
        } else {
            WriteLog("[PATCH] single-instance check not where expected; AllowSecondInstance ignored");
        }
    }
    static const UInt8 kActivatePrologue[6] = {0x81, 0xEC, 0x08, 0x01, 0x00, 0x00};
    if (memcmp((const void*)0x004DD260, kActivatePrologue, 6) == 0) {
        UInt8 buf[6] = {0xE9, 0, 0, 0, 0, 0x90};
        *(UInt32*)(buf + 1) = (UInt32)(uintptr_t)ActivateDetour - (0x004DD260 + 5);
        if (SafeWriteBytes(0x004DD260, buf, 6)) WriteLog("[PATCH] the other players' avatars cannot be activated (no dialogue with them)");
        else WriteLog("[PATCH] could not write the Activate detour; avatars stay talkable");
    } else {
        WriteLog("[PATCH] Activate prologue is not the expected one (another mod patches it?); avatars stay talkable");
    }
    // v0.45: NPC lines shared (Actor::Speak 0x5F7310: "push -1; push 0x9C29C9")
    static const UInt8 kSpeakPrologue[7] = {0x6A, 0xFF, 0x68, 0xC9, 0x29, 0x9C, 0x00};
    if (memcmp((const void*)0x005F7310, kSpeakPrologue, 7) == 0) {
        UInt8 buf[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
        *(UInt32*)(buf + 1) = (UInt32)(uintptr_t)SpeakDetour - (0x005F7310 + 5);
        if (SafeWriteBytes(0x005F7310, buf, 7)) WriteLog("[PATCH] NPC lines said to you are sent to the other players: subtitle and voice ([Dialogue] Share, Subtitles, Voice)");
        else WriteLog("[PATCH] could not write the speech detour; only the dialogue menu's text is shared");
    } else {
        WriteLog("[PATCH] speech prologue is not the expected one (another mod patches it?); only the dialogue menu's text is shared");
    }
    InstallPvpHooks(); // v0.47
    InstallReviveHook(); // v0.48
    InstallHeadTrackHook(); // v0.51
    if (g_cfgRealTimeMenus) {
        // Main::Update gates, then (v0.27) the checks inside the world code itself, which also stop in
        // menu mode: the actor update (0x603500, skips the whole update), the animation update of the
        // references (0x474530, 0x475D80, 0x476080: only the player animated in menus), an actor
        // helper (0x5E7230) and the sky (0x540600). Input, menus, scripts and the player's own
        // update keep the real answer.
        // v0.28: + the frame-time getter (0x405290: returns 0 in menu mode when asked for the world dt)
        // and the sky's dt (0x407A7B).
        static const UInt32 kSites[] = {0x0040D809, 0x0040D817, 0x0040DB5B, 0x0040DBFB, 0x0040DD5F, 0x0040DE3F, 0x0040DE76, 0x0040DEA6,
                                        0x006044C6, 0x005E7316, 0x004745FE, 0x0047462C, 0x0047478A, 0x0047488D, 0x00475F59, 0x00476149, 0x00540603,
                                        0x00405297, 0x00407A7B};
        int done = 0;
        for (UInt32 at : kSites) {
            const UInt8* p = (const UInt8*)at;
            if (p[0] == 0xE8 && at + 5 + *(const UInt32*)(p + 1) == 0x00578F60 && WriteRelCall(at, (UInt32)(uintptr_t)WorldMenuMode)) ++done;
        }
        LogF("[PATCH] real-time menus: %d/%d menu-mode checks redirected (inventory, stats, magic, map and books no longer pause the world)",
             done, (int)(sizeof(kSites) / sizeof(kSites[0])));
    }
}
static bool g_activateHandlerRegistered = false, g_dropHandlerRegistered = false;
static std::vector<UInt32> g_activated;   // guarded by g_lock
static std::vector<UInt32> g_dropped;     // guarded by g_lock

struct WatchedObj { UInt32 ref; DWORD until; int open; int lock; };
static std::vector<WatchedObj> g_watched;
static UInt32 g_openContainer = 0;
static DWORD g_openContainerTick = 0;
static bool g_containerMenuSeen = false;
struct PendingTake { UInt32 ref, owner, key; DWORD due, expire; };
static std::vector<PendingTake> g_pendingTakes;
static std::map<UInt64, UInt32> g_dropCopies;   // (player << 32 | their ref) -> our copy
static std::map<UInt32, UInt64> g_dropOrigin;   // our copy -> (player << 32 | their ref)
struct DropSpawn { DropEvent e; DWORD tick; bool sent; std::vector<UInt32> before; };
static std::vector<DropSpawn> g_dropSpawns;

static bool IsItemType(UInt8 t) {
    switch (t) {
    case kFormType_Apparatus: case kFormType_Armor: case kFormType_Book: case kFormType_Clothing:
    case kFormType_Ingredient: case kFormType_Light: case kFormType_Misc: case kFormType_Weapon:
    case kFormType_Ammo: case kFormType_SoulGem: case kFormType_Key: case kFormType_AlchemyItem:
    case kFormType_SigilStone:
        return true;
    }
    return false;
}

static std::vector<UInt32> g_activatorsFired;        // guarded by g_lock: activators used by anyone
static std::map<UInt32, DWORD> g_remoteActivated;     // activators we fired on another player's behalf
// v0.54: items our player picks up, noted when it happens. A picked-up item made in game (a dropped
// item, or our copy of another player's) is deleted at once, so at the next tick its ID no longer
// led to an item and its pickup was never sent: the player who dropped it kept it on the ground.
static std::vector<UInt32> g_activatedItems; // guarded by g_lock
static bool IsItemRefRaw(TESObjectREFR* r) { return r->baseForm && IsItemType(r->baseForm->typeID); }
static bool IsItemRef(TESObjectREFR* r) {
    __try { return r && IsItemRefRaw(r); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void OnActivateEvent(void* arg0, void* arg1, TESObjectREFR*) {
    auto* target = static_cast<TESObjectREFR*>(arg0);
    auto* who = static_cast<TESObjectREFR*>(arg1);
    if (!target || !who) return;
    bool item = who->refID == 0x14 && IsItemRef(target);
    EnterCriticalSection(&g_lock);
    if (item) { if (g_activatedItems.size() < 64) g_activatedItems.push_back(target->refID); }
    else if (who->refID == 0x14) { if (g_activated.size() < 64) g_activated.push_back(target->refID); }
    else if (g_activatorsFired.size() < 64) g_activatorsFired.push_back(target->refID);
    LeaveCriticalSection(&g_lock);
}

static void SendObjState(UInt32 shared, int open, int lock);
// Doors in the loaded cells, open/locked state; a change (by hand or by script) is shared.
struct DoorState { int open, lock; DWORD seen; };
static std::map<UInt32, DoorState> g_doorStates;
static DWORD g_doorScanTick = 0;
static bool g_doorBaseline = false;
static void ScanDoorsRaw(DWORD now, std::vector<std::pair<UInt32, DoorState>>& changed) {
    TESObjectREFR* player = GetPlayerRef();
    TESObjectCELL* cell = player ? player->parentCell : nullptr;
    if (!cell) return;
    TESObjectCELL* cells[121];
    int n = 0;
    void* tes = *kTESAddr;
    UInt8* grid = tes ? *reinterpret_cast<UInt8**>(static_cast<UInt8*>(tes) + 0x08) : nullptr;
    UInt32 size = grid ? *reinterpret_cast<UInt32*>(grid + 0x0C) : 0;
    UInt8* entries = grid ? *reinterpret_cast<UInt8**>(grid + 0x10) : nullptr;
    if ((cell->flags0 & TESObjectCELL::kFlags0_Interior) || !entries || size == 0 || size > 11) cells[n++] = cell;
    else for (UInt32 i = 0; i < size * size; ++i) {
        TESObjectCELL* c = *reinterpret_cast<TESObjectCELL**>(entries + i * 8);
        if (c) cells[n++] = c;
    }
    int scanned = 0;
    for (int i = 0; i < n; ++i) {
        for (TESObjectCELL::ObjectListEntry* e = &cells[i]->objectList; e && scanned < 400; e = e->next) {
            TESObjectREFR* r = e->refr;
            if (!r || r->typeID != kFormType_REFR || !r->baseForm || r->baseForm->typeID != kFormType_Door) continue;
            if ((r->refID >> 24) == 0xFF || !r->niNode) continue;
            ++scanned;
            int open = (int)EvalCondition("GetOpenState", r, -1);
            int lock = (int)EvalCondition("GetLocked", r, -1);
            if (open == 2 || open == 4) continue; // moving: wait for it to settle
            auto it = g_doorStates.find(r->refID);
            if (it == g_doorStates.end()) { g_doorStates[r->refID] = {open, lock, now}; continue; }
            it->second.seen = now;
            if (it->second.open != open || it->second.lock != lock) {
                it->second.open = open;
                it->second.lock = lock;
                changed.push_back({r->refID, it->second});
            }
        }
    }
}
static bool ScanDoorsSafe(DWORD now, std::vector<std::pair<UInt32, DoorState>>& changed) {
    __try { ScanDoorsRaw(now, changed); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static std::map<UInt32, std::pair<int, int>> g_doorWants;   // door -> (open, lock) wanted by the others
static void ApplyDoorWant(TESObjectREFR* r, int open, int lock) {
    int cur = (int)EvalCondition("GetOpenState", r, -1);
    int locked = (int)EvalCondition("GetLocked", r, -1);
    if (lock >= 0 && locked >= 0 && lock != locked) RunOnRef(r, lock ? "Lock" : "Unlock");
    bool isOpen = cur == 1 || cur == 2;
    if (open >= 0 && cur > 0 && isOpen != (open == 1)) RunOnRef(r, open ? "SetOpenState 1" : "SetOpenState 0");
    auto ds = g_doorStates.find(r->refID);
    if (ds != g_doorStates.end()) { if (open >= 0) ds->second.open = open ? 1 : 3; if (lock >= 0) ds->second.lock = lock; }
}
// v0.51: moments of a scripted scene that only happen on the PC whose NPCs are real. On the others
// those NPCs are puppets driven over the network: they never reach the switch, their own scripts
// never finish, so the scene stays stuck there. The PC whose quest variable shows the moment sends
// it as an "obj" message, open 1, for a reference of that scene (again every 5 s while that
// reference is loaded there); the others do the same here. Never undone: a player still in the
// place must not be locked in.
// action 0: the reference plays its Forward animation here (a wall that opens).
// action 1: the quest variable gets the same value here (what the scene waits for).
struct SceneShare { UInt32 ref, quest; const char* var; int value, action; const char* what; };
static const SceneShare kSceneShares[] = {
    // v0.51 CGPrisonSecretWallRef, Charactergen: opened when Renote reaches the switch.
    {0x0001FC41, 0x0002466E, "secretDoor", 1, 0, "secret wall of the prison cell"},
    // v0.53 SE01Door1REF, SE01Door: the Strange Door opens once Belmyne is dead and the statue has
    // spoken (GatespeechVAR 4), which needs Belmyne's own death script and the guard's fight.
    {0x000133BD, 0x000133BF, "GatespeechVAR", 4, 1, "Strange Door to the Shivering Isles"},
};
static std::set<UInt32> g_sceneWallsOpened;  // shares done here because another player's scene did (until a load)
static std::map<UInt32, DWORD> g_sceneWallSent;
// A local variable of a quest script: nullptr when the quest or the variable is not there.
static double* QuestVarRaw(UInt32 questId, const char* name) {
    TESForm* q = kLookupFormByID(questId);
    if (!q || q->typeID != kFormType_Quest) return nullptr;
    char* events = *(char**)((char*)q + 0x58);              // TESQuest::scriptEventList
    char* script = events ? *(char**)events : nullptr;      // ScriptEventList::m_script
    if (!script) return nullptr;
    UInt32 idx = 0;
    int guard = 0;
    for (char** e = (char**)(script + 0x48); e && guard < 512; e = (char**)e[1], ++guard) { // Script::varList
        char* info = e[0];                                   // VariableInfo: idx +0, name (BSStringT) +0x18
        const char* vname = info ? *(const char**)(info + 0x18) : nullptr;
        if (vname && _stricmp(vname, name) == 0) { idx = *(UInt32*)info; break; }
    }
    if (!idx) return nullptr;
    guard = 0;
    for (char** e = *(char***)(events + 0x0C); e && guard < 512; e = (char**)e[1], ++guard) { // m_vars
        char* var = e[0];                                    // Var: id +0, data +8
        if (var && *(UInt32*)var == idx) return (double*)(var + 8);
    }
    return nullptr;
}
static int QuestVar(UInt32 questId, const char* name) { // -1 = unknown
    __try { double* v = QuestVarRaw(questId, name); return v ? (int)*v : -1; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static bool SetQuestVar(UInt32 questId, const char* name, int value) {
    __try {
        double* v = QuestVarRaw(questId, name);
        if (!v) return false;
        *v = value;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static void UpdateSceneWalls(DWORD now) {
    static DWORD s_tick = 0;
    if ((DWORD)(now - s_tick) < 1000) return;
    s_tick = now;
    for (auto& w : kSceneShares) {
        if (QuestVar(w.quest, w.var) < w.value) continue;
        TESObjectREFR* r = LookupRef(w.ref);
        if (!r || !r->niNode) continue;                      // only while we are there
        DWORD& sent = g_sceneWallSent[w.ref];
        if (sent && (DWORD)(now - sent) < 5000) continue;   // again every 5 s: a player who loads or joins late
        if (!sent) LogF("[OBJECT] scene: %s done here (%08X): shared", w.what, w.ref);
        sent = now;
        SendObjState(w.ref, 1, -1);
    }
}
// A moment of a scene done on another PC (true: this reference is one of them, handled).
static bool ApplySceneShare(TESObjectREFR* r, int open) {
    for (auto& w : kSceneShares) {
        if (w.ref != r->refID) continue;
        if (open != 1 || g_sceneWallsOpened.count(w.ref) || QuestVar(w.quest, w.var) >= w.value) return true; // done here already
        if (w.action == 0) {
            if (!r->niNode) return true;                     // not loaded: sent again while the other player is there
            RunOnRef(r, "PlayGroup Forward 1");
        } else if (!SetQuestVar(w.quest, w.var, w.value)) {
            LogF("[OBJECT] scene: could not set %s of quest %08X", w.var, w.quest);
            return true;
        }
        g_sceneWallsOpened.insert(w.ref);
        LogF("[OBJECT] scene: %s done on another PC (%08X): done here too", w.what, w.ref);
        return true;
    }
    return false;
}
// v0.53: the waiting room behind the Strange Door. After talking to Haskill the player cannot move
// until he has walked to his door (his package ends, his leaveVAR goes to 2, the room fades, then
// the quest gives the controls back and sets stage 201). With another player there, Haskill can be
// the host's puppet here and never finish his walk: the player would stay frozen. If stage 200 lasts
// a minute (normally about 30 s), his walk is declared done; after two minutes the scene is ended.
static void UpdateSceneWatchdog(DWORD now) {
    static DWORD s_tick = 0, s_since = 0;
    static int s_step = 0;
    if ((DWORD)(now - s_tick) < 1000) return;
    s_tick = now;
    UInt32 ids[kMaxPeers];
    TESForm* q = kLookupFormByID(0x000133BF); // SE01Door
    if (!q || q->typeID != kFormType_Quest || static_cast<TESQuest*>(q)->stageIndex != 200 ||
        OtherPlayers(ids, kMaxPeers) == 0) {
        s_since = 0;
        s_step = 0;
        return;
    }
    if (!s_since) { s_since = now; return; }
    DWORD waited = now - s_since;
    if (s_step == 0 && waited > 60000) {
        s_step = 1;
        RunConsoleLine("set SEHaskillREF.leaveVAR to 2");
        LogF("[OBJECT] scene: Haskill did not reach his door in the waiting room after 60 s; his walk is declared done");
    } else if (s_step == 1 && waited > 120000) {
        s_step = 2;
        RunConsoleLine("EnablePlayerControls");
        RunConsoleLine("SetStage SE01Door 201");
        LogF("[OBJECT] scene: the waiting room did not end after 120 s; ended (controls back, SE01Door 201)");
    }
}
static void ScanDoors(DWORD now) {
    if ((DWORD)(now - g_doorScanTick) < 1000) return;
    g_doorScanTick = now;
    std::vector<std::pair<UInt32, DoorState>> changed;
    if (!ScanDoorsSafe(now, changed)) changed.clear();
    // Doors that were changed elsewhere while unloaded here.
    for (auto it = g_doorWants.begin(); it != g_doorWants.end();) {
        TESObjectREFR* r = LookupRef(it->first);
        if (r && r->niNode && g_doorStates.count(r->refID)) {
            int cur = (int)EvalCondition("GetOpenState", r, -1);
            if (cur == 2 || cur == 4) { ++it; continue; }
            ApplyDoorWant(r, it->second.first, it->second.second);
            LogV("[OBJECT] door %08X now loaded: state from the other player applied (open %d, locked %d)", r->refID,
                 it->second.first, it->second.second);
            for (size_t k = 0; k < changed.size(); ++k) if (changed[k].first == r->refID) changed.erase(changed.begin() + k--);
            it = g_doorWants.erase(it);
        } else ++it;
    }
    for (auto& d : changed) {
        bool watched = false;
        for (auto& w : g_watched) if (w.ref == d.first) watched = true; // already shared by the watch list
        if (watched) continue;
        SendObjState(d.first, d.second.open == 1 ? 1 : (d.second.open == 3 ? 0 : -1), d.second.lock);
        LogV("[OBJECT] door %08X changed by itself (open %d, locked %d) -> shared", d.first, d.second.open, d.second.lock);
    }
    // Forget doors not seen for a minute (cell left).
    for (auto it = g_doorStates.begin(); it != g_doorStates.end();)
        if ((DWORD)(now - it->second.seen) > 60000) it = g_doorStates.erase(it); else ++it;
}
static void OnActorDropEvent(void* arg0, void* arg1, TESObjectREFR*) {
    auto* who = static_cast<TESObjectREFR*>(arg0);
    auto* item = static_cast<TESObjectREFR*>(arg1);
    if (!who || !item || who->refID != 0x14) return;
    EnterCriticalSection(&g_lock);
    if (g_dropped.size() < 64) g_dropped.push_back(item->refID);
    LeaveCriticalSection(&g_lock);
}
static void TryRegisterObjectHandlers() {
    if (!g_events || !g_events->RegisterEvent) return;
    if (!g_activateHandlerRegistered) {
        g_activateHandlerRegistered = g_events->RegisterEvent("OnActivate", OnActivateEvent, nullptr, nullptr, nullptr);
        if (g_activateHandlerRegistered) WriteLog("[OBJECT] OnActivate handler registered");
    }
    if (!g_dropHandlerRegistered) {
        g_dropHandlerRegistered = g_events->RegisterEvent("OnActorDrop", OnActorDropEvent, nullptr, nullptr, nullptr);
        if (g_dropHandlerRegistered) WriteLog("[OBJECT] OnActorDrop handler registered");
    }
}

static TESObjectREFR* LookupRef(UInt32 id) {
    TESForm* f = id ? kLookupFormByID(id) : nullptr;
    if (!f || (f->typeID != kFormType_REFR && f->typeID != kFormType_ACHR && f->typeID != kFormType_ACRE)) return nullptr;
    return static_cast<TESObjectREFR*>(f);
}
static bool RefGone(TESObjectREFR* r) {
    __try { return !r || (r->flags & (TESForm::kFormFlags_Deleted | 0x800)) || !r->parentCell; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

// The ID the other PCs know this object by (0 = they cannot know it).
static UInt32 SharedObjId(TESObjectREFR* r) {
    if (UInt32 host = HostRefOfLocal(r->refID)) return host;
    if ((r->refID >> 24) == 0xFF) return g_cfgNpcRole == kNpc_Host && r->IsActor() ? r->refID : 0;
    return r->refID;
}

// Items of a container or actor: base container + changes (countDelta).
static void ReadContentsRaw(TESObjectREFR* r, std::map<UInt32, int>& out) {
    TESForm* base = r->baseForm;
    if (!base) return;
    char* cont = nullptr;
    if (base->typeID == kFormType_Container) cont = (char*)base + 0x24;
    else if (base->typeID == kFormType_NPC || base->typeID == kFormType_Creature) cont = (char*)base + 0x44;
    if (cont) {
        for (RawNode* n = reinterpret_cast<RawNode*>(cont + 8); n; n = n->next) {
            auto* d = static_cast<TESContainer::Data*>(n->item);
            if (d && d->type && d->count > 0 && IsItemType(d->type->typeID)) out[d->type->refID] += d->count;
        }
    }
    ExtraContainerChanges* xc = GetContainerChanges(r);
    if (!xc || !xc->data || !xc->data->objList) return;
    for (RawNode* n = reinterpret_cast<RawNode*>(xc->data->objList); n; n = n->next) {
        auto* e = static_cast<ExtraContainerChanges::EntryData*>(n->item);
        if (e && e->type && IsItemType(e->type->typeID)) out[e->type->refID] += e->countDelta;
    }
}
static bool ReadContents(TESObjectREFR* r, std::map<UInt32, int>& out) {
    __try { ReadContentsRaw(r, out); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void SendObjState(UInt32 shared, int open, int lock) {
    char payload[96];
    sprintf_s(payload, "{\"type\":\"obj\",\"ref\":\"%08X\",\"open\":%d,\"lock\":%d}\n", shared, open, lock);
    SendLine(payload);
}

static void SendContainer(TESObjectREFR* r) {
    UInt32 shared = SharedObjId(r);
    std::map<UInt32, int> items;
    if (!shared || !ReadContents(r, items)) return;
    std::string msg = "{\"type\":\"cont\",\"ref\":\"";
    char buf[48];
    sprintf_s(buf, "%08X\",\"items\":[", shared);
    msg += buf;
    int n = 0;
    for (auto& kv : items) {
        if ((kv.first >> 24) == 0xFF || kv.second < 0 || n >= 200) continue; // made in game: unknown elsewhere
        sprintf_s(buf, "%s[\"%08X\",%d]", n ? "," : "", kv.first, kv.second);
        msg += buf;
        ++n;
    }
    msg += "]}\n";
    if (msg.size() < 8000) SendLine(msg.c_str());
    LogV("[OBJECT] contents of %08X shared (%d kinds of items)", shared, n);
}

static void ProcessLocalObjects(DWORD now) {
    std::vector<UInt32> activated, dropped, fired, items;
    EnterCriticalSection(&g_lock);
    activated.swap(g_activated);
    items.swap(g_activatedItems);
    dropped.swap(g_dropped);
    fired.swap(g_activatorsFired);
    LeaveCriticalSection(&g_lock);
    if (!g_cfgObjectSync) return;
    ScanDoors(now);
    UpdateSceneWalls(now); // v0.51
    // Traps, levers, buttons, trigger zones: fired by anything here -> fired on the other PCs too.
    for (auto it = g_remoteActivated.begin(); it != g_remoteActivated.end();)
        if ((DWORD)(now - it->second) > 2000) it = g_remoteActivated.erase(it); else ++it;
    static std::map<UInt32, std::pair<DWORD, int>> s_fireRate; // activator -> (minute start, count)
    for (UInt32 id : fired) {
        TESObjectREFR* r = LookupRef(id);
        if (!r || !r->baseForm || r->baseForm->typeID != kFormType_Activator) continue;
        if ((id >> 24) == 0xFF || g_remoteActivated.count(id)) continue; // ours only, no echo
        auto& rate = s_fireRate[id];
        if ((DWORD)(now - rate.first) > 60000) rate = {now, 0};
        if (++rate.second > 3) {
            if (rate.second == 4) LogF("[OBJECT] activator %08X fires all the time (trigger zone?): no longer shared", id);
            continue;
        }
        char payload[96];
        sprintf_s(payload, "{\"type\":\"obj\",\"ref\":\"%08X\",\"open\":-1,\"lock\":-1,\"fire\":1}\n", id);
        SendLine(payload);
        LogV("[OBJECT] activator %08X fired here -> shared", id);
    }
    // Items picked up (v0.54: known from the activation itself, the item may already be deleted).
    for (UInt32 id : items) {
        UInt32 owner = 0, key = id;
        auto o = g_dropOrigin.find(id);
        if (o != g_dropOrigin.end()) { owner = (UInt32)(o->second >> 32); key = (UInt32)o->second; }
        else if ((id >> 24) == 0xFF) owner = g_myId;
        bool known = false;
        for (auto& t : g_pendingTakes) if (t.ref == id) { t.expire = now + 15000; known = true; }
        if (!known) g_pendingTakes.push_back({id, owner, key, now + 500, now + 15000});
    }
    for (UInt32 id : activated) {
        TESObjectREFR* r = LookupRef(id);
        if (!r || !r->baseForm || IsAvatarRef(id)) continue;
        UInt8 t = r->baseForm->typeID;
        UInt32 shared = SharedObjId(r);
        if (IsItemType(t)) continue; // noted at the activation
        if (!shared) continue;
        if (t == kFormType_Activator && (id >> 24) != 0xFF && !g_remoteActivated.count(id)) {
            char payload[96];
            sprintf_s(payload, "{\"type\":\"obj\",\"ref\":\"%08X\",\"open\":-1,\"lock\":-1,\"fire\":1}\n", id);
            SendLine(payload);
            LogV("[OBJECT] you used activator %08X -> shared", id);
        }
        if (t == kFormType_Door || t == kFormType_Container) {
            bool known = false;
            for (auto& w : g_watched) if (w.ref == id) { w.until = now + 60000; known = true; }
            if (!known)
                g_watched.push_back({id, now + 60000, (int)EvalCondition("GetOpenState", r, -1),
                                     (int)EvalCondition("GetLocked", r, -1)});
        }
        if (t == kFormType_Container || (r->IsActor() && EvalCondition("GetDead", r, 0) != 0)) {
            g_openContainer = id;
            g_openContainerTick = now;
            g_containerMenuSeen = false;
        }
    }
    // Doors and locks: watched for a minute after we used them (lockpicking, keys, spells).
    static DWORD s_watchTick = 0;
    if ((DWORD)(now - s_watchTick) >= 250) {
        s_watchTick = now;
        for (size_t i = 0; i < g_watched.size();) {
            WatchedObj& w = g_watched[i];
            TESObjectREFR* r = LookupRef(w.ref);
            if (!r || (LONG)(now - w.until) > 0) { g_watched.erase(g_watched.begin() + i); continue; }
            int open = (int)EvalCondition("GetOpenState", r, -1);
            int lock = (int)EvalCondition("GetLocked", r, -1);
            bool stable = open == 1 || open == 3 || open <= 0;
            if (stable && (open != w.open || lock != w.lock)) {
                SendObjState(SharedObjId(r), open == 1 ? 1 : (open == 3 ? 0 : -1), lock);
                LogV("[OBJECT] %08X: open state %d, locked %d -> shared", w.ref, open, lock);
                w.open = open;
                w.lock = lock;
            }
            ++i;
        }
    }
    // Container: its contents are shared when its menu closes.
    if (g_openContainer) {
        bool menu = IsMenuModeSafe();
        if (menu) g_containerMenuSeen = true;
        else if (g_containerMenuSeen) {
            TESObjectREFR* r = LookupRef(g_openContainer);
            if (r) SendContainer(r);
            g_openContainer = 0;
        } else if ((DWORD)(now - g_openContainerTick) > 3000) {
            g_openContainer = 0;
        }
    }
    // Items picked up: gone from the world a moment after the activation.
    for (size_t i = 0; i < g_pendingTakes.size();) {
        PendingTake& t = g_pendingTakes[i];
        if ((LONG)(now - t.due) < 0) { ++i; continue; }
        bool gone = RefGone(LookupRef(t.ref));
        if (gone && (t.owner || (t.key >> 24) != 0xFF)) {
            char payload[96];
            sprintf_s(payload, "{\"type\":\"take\",\"ref\":\"%08X\",\"owner\":%u}\n", t.key, t.owner);
            SendLine(payload);
            LogF("[OBJECT] you took %08X (owner %u) -> shared", t.key, t.owner);
        }
        if (!gone && (LONG)(now - t.expire) < 0) { t.due = now + 250; ++i; continue; } // still there: look again
        g_pendingTakes.erase(g_pendingTakes.begin() + i);
    }
    // Items dropped: the others get a copy at the same place.
    for (UInt32 id : dropped) {
        TESObjectREFR* r = LookupRef(id);
        if (!r || !r->baseForm) continue;
        if ((r->baseForm->refID >> 24) == 0xFF) EnsureAnnounced(r->baseForm->refID);
        int count = 1;
        for (BSExtraData* x = r->baseExtraList.m_data; x; x = x->next)
            if (x->type == kExtraData_Count) count = static_cast<ExtraCount*>(x)->count;
        float* p = r->GetPos();
        char payload[160];
        sprintf_s(payload, "{\"type\":\"drop\",\"item\":\"%08X\",\"ref\":\"%08X\",\"n\":%d,\"x\":%.1f,\"y\":%.1f,\"z\":%.1f}\n",
                  r->baseForm->refID, id, count < 1 ? 1 : count, (double)p[0], (double)p[1], (double)p[2]);
        SendLine(payload);
        LogV("[OBJECT] you dropped %08X x%d -> shared", r->baseForm->refID, count);
    }
}

static TESObjectREFR* FindNewItemRefRaw(TESObjectCELL* cell, UInt32 baseID, const std::vector<UInt32>& before) {
    for (TESObjectCELL::ObjectListEntry* e = cell ? &cell->objectList : nullptr; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (!r || r->typeID != kFormType_REFR || (r->refID >> 24) != 0xFF || g_dropOrigin.count(r->refID)) continue;
        if (r->flags & (TESForm::kFormFlags_Deleted | 0x800)) continue;
        if (std::find(before.begin(), before.end(), r->refID) != before.end()) continue;
        if (r->baseForm && r->baseForm->refID == baseID) return r;
    }
    return nullptr;
}
// Items of that kind already in the cell before our PlaceAtMe.
static void ListItemRefsRaw(TESObjectCELL* cell, UInt32 baseID, std::vector<UInt32>& out) {
    for (TESObjectCELL::ObjectListEntry* e = cell ? &cell->objectList : nullptr; e; e = e->next) {
        TESObjectREFR* r = e->refr;
        if (r && r->typeID == kFormType_REFR && r->baseForm && r->baseForm->refID == baseID) out.push_back(r->refID);
    }
}
static void ListItemRefs(TESObjectCELL* cell, UInt32 baseID, std::vector<UInt32>& out) {
    __try { ListItemRefsRaw(cell, baseID, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { out.clear(); }
}

static TESObjectREFR* FindNewItemRef(TESObjectCELL* cell, UInt32 baseID, const std::vector<UInt32>& before) {
    __try { return FindNewItemRefRaw(cell, baseID, before); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static void ApplyRemoteObjects(DWORD now) {
    std::vector<ObjEvent> objs;
    std::vector<ContEvent> conts;
    std::vector<TakeEvent> takes;
    std::vector<DropEvent> drops;
    EnterCriticalSection(&g_lock);
    objs.swap(g_objQueue);
    conts.swap(g_contQueue);
    takes.swap(g_takeQueue);
    drops.swap(g_dropQueue);
    LeaveCriticalSection(&g_lock);
    if (!g_cfgObjectSync) return;
    for (auto& o : objs) {
        TESObjectREFR* r = LookupRef(LocalOfHost(o.ref));
        if (!r || !r->baseForm) continue;
        if (o.fire) {
            // The same trap/lever fired there: run its OnActivate script here (player as actor).
            if (r->baseForm->typeID != kFormType_Activator || g_remoteActivated.count(r->refID)) continue;
            g_remoteActivated[r->refID] = now;
            RunOnRef(r, "Activate player 1");
            LogV("[OBJECT] activator %08X fired on another PC: activated here", r->refID);
            continue;
        }
        if (o.open == 1 && !o.fire && ApplySceneShare(r, o.open)) continue; // v0.51/v0.53 scene moments
        // A door changed on another PC: remember its new state so our scan does not send it back.
        auto ds = g_doorStates.find(r->refID);
        if (ds != g_doorStates.end()) { if (o.open >= 0) ds->second.open = o.open ? 1 : 3; ds->second.lock = o.lock; }
        if (r->baseForm->typeID == kFormType_Door && !r->niNode) {
            g_doorWants[r->refID] = {o.open, o.lock}; // not loaded here: applied when we get there
            LogV("[OBJECT] door %08X changed elsewhere but not loaded here: remembered", r->refID);
            continue;
        }
        int lock = (int)EvalCondition("GetLocked", r, -1);
        if (o.lock >= 0 && lock >= 0 && o.lock != lock) RunOnRef(r, o.lock ? "Lock" : "Unlock");
        if (r->baseForm->typeID == kFormType_Door && o.open >= 0) {
            int open = (int)EvalCondition("GetOpenState", r, -1);
            bool isOpen = open == 1 || open == 2;
            if (open > 0 && isOpen != (o.open == 1)) RunOnRef(r, o.open ? "SetOpenState 1" : "SetOpenState 0");
            else if (open == 2 || open == 4) g_doorWants[r->refID] = {o.open, o.lock}; // moving: redo when settled
        }
        // Do not send it back from our watch list.
        for (auto& w : g_watched)
            if (w.ref == r->refID) { w.open = (int)EvalCondition("GetOpenState", r, -1); w.lock = o.lock; }
        LogF("[OBJECT] %08X: open %d, locked %d (from another player)", r->refID, o.open, o.lock);
    }
    for (auto& c : conts) {
        TESObjectREFR* r = LookupRef(LocalOfHost(c.ref));
        std::map<UInt32, int> mine;
        if (!r || !ReadContents(r, mine)) continue;
        std::map<UInt32, int> theirs;
        for (auto& it : c.items) theirs[it.first] = it.second;
        int added = 0, removed = 0;
        char cmd[64];
        for (auto& kv : theirs) {
            int have = mine.count(kv.first) ? mine[kv.first] : 0;
            TESForm* f = kLookupFormByID(kv.first);
            if (!f || !IsItemType(f->typeID) || kv.second == have) continue;
            if (kv.second > have) { sprintf_s(cmd, "AddItem %08X %d", kv.first, kv.second - have); ++added; }
            else { sprintf_s(cmd, "RemoveItem %08X %d", kv.first, have - kv.second); ++removed; }
            RunOnRef(r, cmd);
        }
        for (auto& kv : mine) {
            if (theirs.count(kv.first) || kv.second <= 0 || (kv.first >> 24) == 0xFF) continue;
            sprintf_s(cmd, "RemoveItem %08X %d", kv.first, kv.second);
            RunOnRef(r, cmd);
            ++removed;
        }
        if (added || removed) LogV("[OBJECT] container %08X updated from another player (+%d / -%d kinds)", r->refID,
                                   added, removed);
    }
    for (auto& t : takes) {
        UInt32 local = 0;
        if (!t.owner || t.owner == g_myId) local = t.ref;
        else {
            auto it = g_dropCopies.find(((UInt64)t.owner << 32) | t.ref);
            if (it != g_dropCopies.end()) local = it->second;
        }
        if (!t.owner && (local >> 24) == 0xFF) continue;
        TESObjectREFR* r = LookupRef(local);
        if (!r || RefGone(r) || r->IsActor()) {
            LogV("[OBJECT] player %u took %08X (owner %u): not here any more", t.peer, t.ref, t.owner);
            continue;
        }
        RunOnRef(r, "Disable");
        if ((local >> 24) == 0xFF) RunOnRef(r, "MarkForDelete");
        g_dropOrigin.erase(local);
        for (auto it = g_dropCopies.begin(); it != g_dropCopies.end(); ++it)
            if (it->second == local) { g_dropCopies.erase(it); break; }
        LogF("[OBJECT] %08X taken by player %u: removed here", local, t.peer);
    }
    for (auto& d : drops) g_dropSpawns.push_back({d, now, false, {}});
    // Dropped items: one copy at a time (PlaceAtMe, then found as the newest item of that kind).
    if (!g_dropSpawns.empty()) {
        DropSpawn& s = g_dropSpawns.front();
        TESObjectREFR* player = GetPlayerRef();
        UInt32 localItem = MapRemoteForm(s.e.peer, s.e.item);
        TESForm* item = kLookupFormByID(localItem);
        if (!item && (s.e.item >> 24) == 0xFF && (DWORD)(now - s.tick) < 3000 && !s.sent) return; // recipe on its way
        if (!player || !item || !IsItemType(item->typeID)) { g_dropSpawns.erase(g_dropSpawns.begin()); return; }
        if (!s.sent) {
            ListItemRefs(player->parentCell, localItem, s.before);
            char cmd[48];
            sprintf_s(cmd, "PlaceAtMe %08X 1", localItem);
            RunOnRef(player, cmd);
            s.sent = true;
            s.tick = now;
            return;
        }
        TESObjectREFR* found = FindNewItemRef(player->parentCell, localItem, s.before);
        if (found) {
            UInt64 key = ((UInt64)s.e.peer << 32) | s.e.ref;
            g_dropCopies[key] = found->refID;
            g_dropOrigin[found->refID] = key;
            MoveRef(found, s.e.x, s.e.y, s.e.z, 0);
            // v0.54: ours to take. Without an owner, an item in an owned house or shop belongs to the
            // cell's owner, so picking up what the other player dropped was theft.
            RunOnRef(found, "SetOwnership");
            if (s.e.count > 1) {
                char cmd[48];
                sprintf_s(cmd, "SetRefCount %d", s.e.count);
                RunOnRef(found, cmd);
            }
            LogV("[OBJECT] player %u dropped %08X x%d: copy %08X placed here", s.e.peer, s.e.item, s.e.count, found->refID);
            g_dropSpawns.erase(g_dropSpawns.begin());
        } else if ((DWORD)(now - s.tick) > 2000) {
            g_dropSpawns.erase(g_dropSpawns.begin());
        }
    }
}

// ---------------------------------------------------------------- v0.20 character sheet
static DWORD g_sheetTick = 0, g_sheetSentTick = 0;
static UInt32 g_sheetHash = 0;
static bool SendSheetIfNeeded(DWORD now) {
    if ((DWORD)(now - g_sheetTick) < 5000) return true;
    g_sheetTick = now;
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return true;
    float av[29];
    for (int i = 0; i < 29; ++i) av[i] = BaseAV(player, SheetCode(i));
    int level = (int)EvalCondition("GetLevel", player, 1);
    std::map<UInt32, int> items;
    ReadContents(player, items);
    int gold = items.count(0xF) ? items[0xF] : 0;
    int bounty = (int)EvalCondition("GetCrimeGold", player, 0);
    float scale = player->scale > 0 ? player->scale : 1.0f;
    UInt32 hash = 2166136261u;
    auto mix = [&hash](const void* p, size_t n) {
        for (size_t i = 0; i < n; ++i) hash = (hash ^ ((const UInt8*)p)[i]) * 16777619u;
    };
    mix(av, sizeof(av)); mix(&level, 4); mix(&gold, 4); mix(&bounty, 4); mix(&scale, 4);
    if (hash == g_sheetHash && (DWORD)(now - g_sheetSentTick) < 30000) return true; // newcomers get it within 30 s
    g_sheetHash = hash;
    g_sheetSentTick = now;
    std::string msg = "{\"type\":\"sheet\",\"lvl\":";
    char buf[96];
    sprintf_s(buf, "%d,\"av\":[", level);
    msg += buf;
    for (int i = 0; i < 29; ++i) {
        sprintf_s(buf, "%s%.0f", i ? "," : "", (double)(av[i] < 0 ? 0 : av[i]));
        msg += buf;
    }
    sprintf_s(buf, "],\"gold\":%d,\"bounty\":%d,\"scale\":%.3f}\n", gold, bounty, (double)scale);
    msg += buf;
    LogV("[SHEET] your character sheet sent (level %d)", level);
    return SendLine(msg.c_str());
}

// ---------------------------------------------------------------- v0.20 quest catch-up
// When a player joins, everybody sends the current stage of every started quest; each PC then
// applies only the stages that are further than its own (ApplyQueuedQuests).
static bool SendQuestCatchUp() {
    if (!InterlockedExchange(&g_catchUpPending, 0)) return true;
    if (!g_cfgQuestSync || !g_cfgQuestCatchUp || !g_questBaselineReady) {
        if (g_cfgQuestSync && g_cfgQuestCatchUp) InterlockedExchange(&g_catchUpPending, 1); // after the first scan
        return true;
    }
    int count = CollectQuests();
    int sent = 0;
    for (int i = 0; i < count; ++i) {
        TESQuest* q = g_questPtrs[i];
        if (!q->stageIndex || QuestExcluded(q->refID)) continue;
        char payload[96];
        sprintf_s(payload, "{\"type\":\"quest\",\"quest\":\"%08X\",\"stage\":%u}\n", q->refID, (unsigned)q->stageIndex);
        if (!SendLine(payload)) return false;
        ++sent;
    }
    LogF("[QUEST] catch-up: the stages of %d started quests were sent (the others keep only what is further)", sent);
    return true;
}

// ---------------------------------------------------------------- v0.20 versions and reconnection
static std::set<UInt32> g_versionWarned;
static void RunConsoleLine(const char* line) {
    if (g_console && g_console->RunScriptLine2) g_console->RunScriptLine2(line, nullptr, true);
}
static void ShowInGameMessage(const char* text) {
    char cmd[200];
    sprintf_s(cmd, "Message \"%s\"", text);
    if (g_console && g_console->RunScriptLine2) g_console->RunScriptLine2(cmd, nullptr, true);
}
static void CheckVersions() {
    PeerState copy[kMaxPeers];
    EnterCriticalSection(&g_lock);
    memcpy(copy, g_peers, sizeof(copy));
    LeaveCriticalSection(&g_lock);
    for (auto& p : copy) {
        if (!p.active || !p.hasState || g_versionWarned.count(p.id)) continue;
        if (strcmp(p.ver, OLAN_VERSION_STR) == 0) { g_versionWarned.insert(p.id); continue; }
        g_versionWarned.insert(p.id);
        char text[160];
        sprintf_s(text, "OblivionLAN: player %u has version %s, you have " OLAN_VERSION_STR ". Use the same DLL on all PCs.",
                  p.id, p.ver[0] ? p.ver : "older than 0.20");
        WriteLog(text);
        ShowInGameMessage(text);
    }
}

// ---- v0.52 [Mods] Warn
static UInt32 Crc32Lower(const char* text) {
    UInt32 crc = 0xFFFFFFFF;
    for (const char* c = text; *c; ++c) {
        crc ^= (UInt8)tolower((unsigned char)*c);
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
    }
    return ~crc;
}
// The loaded mods in load order (DataHandler: numLoadedMods +0x8D0, modsByID[255] +0x8D4, file name +0x1C).
static int OwnModsRaw(char names[][64], int max) {
    char* dh = (char*)*kDataHandlerAddr;
    if (!dh) return 0;
    UInt32 count = *(UInt32*)(dh + 0x8D0);
    if (count == 0 || count > 255) return 0;
    int n = 0;
    for (UInt32 i = 0; i < count && n < max; ++i) {
        char* file = *(char**)(dh + 0x8D4 + i * 4);
        if (!file) return 0;
        strncpy_s(names[n], 64, file + 0x1C, _TRUNCATE);
        ++n;
    }
    return n;
}
static int OwnMods(char names[][64], int max) {
    __try { return OwnModsRaw(names, max); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static char g_ownMods[255][64];
static int g_ownModCount = -1;
static void SendModsIfNeeded() {
    if (!g_myId) return; // no welcome yet: the server's version is not known
    if (!InterlockedExchange(&g_modsDirty, 0)) return;
    if (g_ownModCount < 0) {
        g_ownModCount = OwnMods(g_ownMods, 255);
        LogF("[MODS] %d mods loaded", g_ownModCount);
        for (int i = 0; i < g_ownModCount; ++i) LogV("[MODS] %02X %s", i, g_ownMods[i]);
    }
    if (g_ownModCount <= 0) return;
    if (!InterlockedCompareExchange(&g_serverMods, 0, 0)) {
        static bool s_noted = false;
        if (!s_noted) WriteLog("[MODS] the relay server is older than 0.52: mod lists are not compared until the host restarts it with the new server.py");
        s_noted = true;
        return;
    }
    std::string msg = "{\"type\":\"mods\",\"list\":[";
    char buf[16];
    for (int i = 0; i < g_ownModCount; ++i) {
        sprintf_s(buf, i ? ",%u" : "%u", Crc32Lower(g_ownMods[i]));
        msg += buf;
    }
    msg += "]}\n";
    SendLine(msg.c_str());
}
// A mod file name that is safe inside a console Message "..." line.
static void SafeModName(const char* in, char* out, size_t size) {
    size_t n = 0;
    for (const char* c = in; *c && n + 1 < size; ++c)
        if (isalnum((unsigned char)*c) || strchr(" -_.()[]+,!&", *c)) out[n++] = *c;
    out[n] = 0;
}
static std::map<UInt32, UInt32> g_modsWarned; // player -> CRC of the list already compared
static void CheckMods() {
    if (!g_cfgModsWarn || g_ownModCount <= 0) return;
    std::map<UInt32, std::vector<UInt32>> lists;
    UInt32 ids[kMaxPeers];
    int others = OtherPlayers(ids, kMaxPeers);
    EnterCriticalSection(&g_lock);
    lists = g_peerMods;
    LeaveCriticalSection(&g_lock);
    for (auto& kv : lists) {
        bool active = false;
        for (int i = 0; i < others; ++i) active |= ids[i] == kv.first;
        if (!active || kv.second.empty()) continue;
        UInt32 sig = 0x12345678;
        for (UInt32 v : kv.second) sig = sig * 31 + v;
        auto w = g_modsWarned.find(kv.first);
        if (w != g_modsWarned.end() && w->second == sig) continue;
        g_modsWarned[kv.first] = sig;
        const std::vector<UInt32>& theirs = kv.second;
        std::vector<UInt32> mine;
        for (int i = 0; i < g_ownModCount; ++i) mine.push_back(Crc32Lower(g_ownMods[i]));
        char who[40];
        PlayerNameOf(kv.first, who, sizeof(who));
        if (mine == theirs) { LogF("[MODS] %s has the same %d mods in the same order", who, g_ownModCount); continue; }
        // Only here, only there, and the first mod both have at another place.
        int onlyMine = 0, onlyTheirs = 0, firstOnlyMine = -1, firstMoved = -1, movedTo = -1;
        for (int i = 0; i < (int)mine.size(); ++i) {
            auto at = std::find(theirs.begin(), theirs.end(), mine[i]);
            if (at == theirs.end()) {
                ++onlyMine;
                if (firstOnlyMine < 0) firstOnlyMine = i;
                LogF("[MODS] only on your PC, not on %s's: %s (%02X)", who, g_ownMods[i], i);
            } else if (firstMoved < 0 && (int)(at - theirs.begin()) != i) {
                firstMoved = i;
                movedTo = (int)(at - theirs.begin());
            }
        }
        for (UInt32 v : theirs) if (std::find(mine.begin(), mine.end(), v) == mine.end()) ++onlyTheirs;
        LogF("[MODS] %s: %d mods there, %d here; %d only here, %d only there%s", who, (int)theirs.size(), (int)mine.size(),
             onlyMine, onlyTheirs, firstMoved >= 0 ? "; load order differs" : "");
        if (firstMoved >= 0)
            LogF("[MODS] first mod at another place: %s, %02X here, %02X on %s's PC", g_ownMods[firstMoved], firstMoved, movedTo, who);
        char text[190], mod[64];
        sprintf_s(text, "OblivionLAN: %s does not have the same mods as you. What comes from those mods will not match.", who);
        ShowInGameMessage(text);
        if (onlyMine) {
            SafeModName(g_ownMods[firstOnlyMine], mod, sizeof(mod));
            if (onlyMine == 1) sprintf_s(text, "Only on your PC: %s.", mod);
            else sprintf_s(text, "Only on your PC: %s and %d more (see OblivionLAN_plugin.log).", mod, onlyMine - 1);
            ShowInGameMessage(text);
        }
        if (onlyTheirs) {
            sprintf_s(text, "%d mod%s only on %s's PC (named on their screen).", onlyTheirs, onlyTheirs > 1 ? "s" : "", who);
            ShowInGameMessage(text);
        }
        if (!onlyMine && !onlyTheirs && firstMoved >= 0) {
            SafeModName(g_ownMods[firstMoved], mod, sizeof(mod));
            sprintf_s(text, "Same mods, other load order: %s is %02X here and %02X there. Use the same order on every PC.",
                      mod, firstMoved, movedTo);
            ShowInGameMessage(text);
        }
    }
}

// Reconnection: a background probe checks that the server answers, then the game thread
// connects (no 2 s freeze of the game while the server is down).
static bool g_wantConnection = false;     // connected once, not disconnected on purpose
static volatile LONG g_probeState = 0;     // 0 idle, 1 running, 2 server answers, 3 no answer
static DWORD g_probeTick = 0;
static DWORD g_probeDelay = 3000;

static DWORD WINAPI ProbeServer(LPVOID) {
    WSADATA data;
    LONG result = 3;
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0) {
        addrinfo hints = {}, *found = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char port[8];
        sprintf_s(port, "%d", g_cfgPort);
        if (getaddrinfo(g_cfgServer, port, &hints, &found) == 0 && found) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s != INVALID_SOCKET) {
                u_long nb = 1;
                ioctlsocket(s, FIONBIO, &nb);
                connect(s, found->ai_addr, (int)found->ai_addrlen);
                fd_set w, f;
                FD_ZERO(&w); FD_SET(s, &w);
                FD_ZERO(&f); FD_SET(s, &f);
                timeval timeout = {2, 0};
                if (select(0, nullptr, &w, &f, &timeout) == 1 && FD_ISSET(s, &w)) result = 2;
                closesocket(s);
            }
            freeaddrinfo(found);
        }
        WSACleanup();
    }
    InterlockedExchange(&g_probeState, result);
    return 0;
}

static void AutoReconnect(DWORD now) {
    if (!g_inGame || g_socket != INVALID_SOCKET || !(g_wantConnection || g_cfgAutoConnect)) return;
    LONG st = InterlockedCompareExchange(&g_probeState, 0, 0);
    if (st == 1) return;
    if (st == 2) {
        InterlockedExchange(&g_probeState, 0);
        if (ConnectAndLog()) { g_probeDelay = 3000; WriteLog("[NET] reconnected automatically"); }
        return;
    }
    if (st == 3) {
        InterlockedExchange(&g_probeState, 0);
        g_probeDelay = g_probeDelay < 30000 ? g_probeDelay * 2 : 30000;
    }
    if ((DWORD)(now - g_probeTick) < g_probeDelay) return;
    g_probeTick = now;
    InterlockedExchange(&g_probeState, 1);
    HANDLE h = CreateThread(nullptr, 0, ProbeServer, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else InterlockedExchange(&g_probeState, 0);
}

// ---------------------------------------------------------------- v0.20 leftover NPC copies
// Copies of host actors are real references: if the game is saved while they exist, they would
// come back frozen after loading. Their IDs and bases are kept in the ini and removed after a load.
static DWORD g_copiesSavedTick = 0;
static size_t g_copiesSavedCount = (size_t)-1;
static void SaveCopyList(DWORD now) {
    if (g_npcCopyOf.size() == g_copiesSavedCount || (DWORD)(now - g_copiesSavedTick) < 2000) return;
    g_copiesSavedTick = now;
    g_copiesSavedCount = g_npcCopyOf.size();
    std::string list;
    char buf[24];
    for (auto& kv : g_npcCopyOf) {
        TESObjectREFR* r = LookupActor(kv.second);
        if (!r || !r->baseForm || list.size() > 1800) continue;
        sprintf_s(buf, "%s%08X:%08X", list.empty() ? "" : ",", kv.second, r->baseForm->refID);
        list += buf;
    }
    WritePrivateProfileStringA("Copies", "List", list.c_str(), g_iniPath);
}
static void RemoveLeftoverCopies() {
    char list[2048] = {};
    GetPrivateProfileStringA("Copies", "List", "", list, sizeof(list), g_iniPath);
    int removed = 0;
    for (char* p = list; *p;) {
        char* end = nullptr;
        UInt32 ref = (UInt32)strtoul(p, &end, 16);
        if (end == p || *end != ':') break;
        UInt32 base = (UInt32)strtoul(end + 1, &end, 16);
        TESObjectREFR* r = (ref >> 24) == 0xFF ? LookupActor(ref) : nullptr;
        if (r && r->baseForm && r->baseForm->refID == base) {
            RunOnRef(r, "Disable");
            RunOnRef(r, "MarkForDelete");
            ++removed;
        }
        p = *end == ',' ? end + 1 : end;
    }
    if (removed) LogF("[NPC] removed %d copies of host actors saved in this game", removed);
    WritePrivateProfileStringA("Copies", "List", "", g_iniPath);
}

// ---------------------------------------------------------------- v0.20 items made by players
// Potions, spells and enchanted items made in game get FF form IDs that exist on one PC only.
// When one is made (xOBSE OnCreatePotion / OnCreateSpell / OnEnchant), or first used, its recipe
// is sent (name, effects, base item, charge...) and the other PCs make the same form, then map
// (player, their ID) -> our ID. Equipment, spells and dropped items use that map.
static std::map<UInt64, UInt32> g_remoteForms;         // (peer << 32 | their id) -> our form
static std::map<UInt32, UInt64> g_remoteFormsRev;      // our clone -> (peer, their id)
static std::set<UInt32> g_announced;                   // our FF forms already described to the others
static std::vector<UInt32> g_madeLocal;                // forms just made here (game thread)
static bool g_madeHandlersRegistered = false;

static UInt64 PeerKey(UInt32 peer, UInt32 id) { return ((UInt64)peer << 32) | id; }

// Our form for a form ID named by another player (FF ones go through the map).
static UInt32 MapRemoteForm(UInt32 peer, UInt32 id) {
    if ((id >> 24) != 0xFF) return id;
    auto it = g_remoteForms.find(PeerKey(peer, id));
    return it != g_remoteForms.end() && kLookupFormByID(it->second) ? it->second : 0;
}

static void OnMadeEvent(void* arg0, void*, TESObjectREFR*) {
    auto* f = static_cast<TESForm*>(arg0);
    if (f && (f->refID >> 24) == 0xFF) g_madeLocal.push_back(f->refID);
}
static void OnCreatePotionEvent(void* arg0, void* arg1, TESObjectREFR*) {
    if (arg1) OnMadeEvent(arg0, nullptr, nullptr); // arg1 = 1 only for a new potion form
}
static void TryRegisterMadeHandlers() {
    if (g_madeHandlersRegistered || !g_events || !g_events->RegisterEvent) return;
    bool a = g_events->RegisterEvent("OnEnchant", OnMadeEvent, nullptr, nullptr, nullptr);
    bool b = g_events->RegisterEvent("OnCreateSpell", OnMadeEvent, nullptr, nullptr, nullptr);
    bool c = g_events->RegisterEvent("OnCreatePotion", OnCreatePotionEvent, nullptr, nullptr, nullptr);
    g_madeHandlersRegistered = a || b || c;
    if (g_madeHandlersRegistered) LogF("[MADE] creation handlers registered (enchant %d, spell %d, potion %d)", a, b, c);
}

// Name of a form by its type (TESFullName offsets from the SDK).
static const char* FormNameRaw(TESForm* f) {
    switch (f->typeID) {
    case kFormType_Weapon: case kFormType_Armor: case kFormType_Clothing:
        return ((TESFullName*)((char*)f + 0x24))->name.m_data;
    case kFormType_AlchemyItem: return ((AlchemyItem*)f)->magicItem.name.m_data;
    case kFormType_Spell: case kFormType_Enchantment: return ((MagicItemForm*)f)->magicItem.name.m_data;
    }
    return nullptr;
}
static EffectItemList* FormEffectsRaw(TESForm* f) {
    switch (f->typeID) {
    case kFormType_AlchemyItem: return &((AlchemyItem*)f)->magicItem.list;
    case kFormType_Spell: case kFormType_Enchantment: return &((MagicItemForm*)f)->magicItem.list;
    }
    return nullptr;
}
static TESEnchantableForm* EnchantableRaw(TESForm* f) {
    switch (f->typeID) {
    case kFormType_Weapon: return &((TESObjectWEAP*)f)->enchantable;
    case kFormType_Armor: return &((TESObjectARMO*)f)->enchantable;
    case kFormType_Clothing: return &((TESObjectCLOT*)f)->enchantable;
    }
    return nullptr;
}
static const char* ItemModelRaw(TESForm* f) {
    switch (f->typeID) {
    case kFormType_Weapon: return ((TESObjectWEAP*)f)->model.GetModelPath();
    case kFormType_Armor: return ((TESObjectARMO*)f)->bipedModel.bipedModel[0].GetModelPath();
    case kFormType_Clothing: return ((TESObjectCLOT*)f)->bipedModel.bipedModel[0].GetModelPath();
    }
    return nullptr;
}
static float ItemStatRaw(TESForm* f) {
    switch (f->typeID) {
    case kFormType_Weapon: return (float)((TESObjectWEAP*)f)->attackDmg.damage + ((TESObjectWEAP*)f)->weight.weight * 1000;
    case kFormType_Armor: return (float)((TESObjectARMO*)f)->armorRating + ((TESObjectARMO*)f)->weight.weight * 1000;
    case kFormType_Clothing: return ((TESObjectCLOT*)f)->weight.weight * 1000;
    }
    return 0;
}

// The base item an enchanted item was made from: same kind, same model, same weight and damage/armour.
static UInt32 FindBaseItemRaw(TESForm* made) {
    void* dh = *(void**)0x00B33A98;
    if (!dh) return 0;
    char* head = *(char**)dh;                  // BoundObjectListHead
    if (!head) return 0;
    const char* model = ItemModelRaw(made);
    float stat = ItemStatRaw(made);
    int guard = 0;
    for (TESForm* o = *(TESForm**)(head + 4); o && guard < 200000; o = *(TESForm**)((char*)o + 0x20), ++guard) {
        if (o->typeID != made->typeID || (o->refID >> 24) == 0xFF) continue;
        const char* m = ItemModelRaw(o);
        if (!m || !model || _stricmp(m, model) != 0) continue;
        if (fabs(ItemStatRaw(o) - stat) > 0.5f) continue;
        return o->refID;
    }
    return 0;
}

static bool SafePath(const char* p, char* out, size_t size) {
    size_t n = 0;
    for (; p && p[n] && n < size - 1; ++n) {
        char c = p[n] == '\\' ? '/' : p[n];
        if (!isalnum((unsigned char)c) && !strchr("/_. -", c)) return false;
        out[n] = c;
    }
    out[n] = 0;
    return true;
}

static bool DescribeFormRaw(TESForm* f, MadeForm& m) {
    m.id = f->refID;
    const char* name = FormNameRaw(f);
    strncpy_s(m.name, name ? name : "", _TRUNCATE);
    EffectItemList* fx = nullptr;
    if (f->typeID == kFormType_AlchemyItem) {
        auto* a = (AlchemyItem*)f;
        strcpy_s(m.kind, "potion");
        fx = &a->magicItem.list;
        if (!SafePath(a->model.GetModelPath(), m.model, sizeof(m.model))) m.model[0] = 0;
        if (!SafePath(a->icon.ddsPath.m_data, m.icon, sizeof(m.icon))) m.icon[0] = 0;
        m.weight = a->weight.weight;
        m.value = a->goldValue;
        m.sflags = a->moreFlags;
    } else if (f->typeID == kFormType_Spell) {
        auto* sp = (SpellItem*)f;
        strcpy_s(m.kind, "spell");
        fx = &sp->magicItem.list;
        m.stype = sp->spellType; m.cost = sp->magickaCost; m.level = sp->masteryLevel; m.sflags = sp->spellFlags;
    } else if (EnchantableRaw(f)) {
        TESEnchantableForm* e = EnchantableRaw(f);
        if (!e->enchantItem) return false;
        strcpy_s(m.kind, "ench");
        m.base = FindBaseItemRaw(f);
        if (!m.base) return false;
        m.enchId = e->enchantItem->refID;
        m.etype = e->enchantItem->enchantType;
        m.charge = *(UInt32*)((char*)e->enchantItem + 0x38);
        m.cost = *(UInt32*)((char*)e->enchantItem + 0x3C);
        m.sflags = *(UInt8*)((char*)e->enchantItem + 0x40);
        m.level = e->enchantment; // max charge (weapons)
        fx = &e->enchantItem->magicItem.list;
        m.value = f->typeID == kFormType_Weapon ? ((TESObjectWEAP*)f)->value.value
                : (f->typeID == kFormType_Armor ? ((TESObjectARMO*)f)->value.value : ((TESObjectCLOT*)f)->value.value);
    } else return false;
    m.fxCount = 0;
    for (EffectItemList::Entry* e = &fx->effectList; e && m.fxCount < 8; e = e->next) {
        EffectItem* it = e->effectItem;
        if (!it || it->scriptEffectInfo) continue; // scripted effects cannot be remade
        m.fx[m.fxCount++] = {it->effectCode, it->magnitude, it->area, it->duration, it->range, it->actorValueOrOther};
    }
    return m.fxCount > 0 || strcmp(m.kind, "ench") == 0;
}
static bool DescribeForm(TESForm* f, MadeForm& m) {
    __try { return DescribeFormRaw(f, m); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void HexOf(const char* s, char* out, size_t size) {
    size_t n = 0;
    for (; s[n] && 2 * n + 2 < size; ++n) sprintf_s(out + 2 * n, size - 2 * n, "%02X", (unsigned char)s[n]);
    out[2 * n] = 0;
}

// Describes one of our made forms to the other players (once per connection).
static void EnsureAnnounced(UInt32 formId) {
    if ((formId >> 24) != 0xFF || g_announced.count(formId) || g_socket == INVALID_SOCKET) return;
    TESForm* f = kLookupFormByID(formId);
    if (!f) return;
    g_announced.insert(formId);
    MadeForm m = {};
    if (!DescribeForm(f, m)) { LogV("[MADE] %08X (type %d) cannot be described to the others", formId, f->typeID); return; }
    char nameHex[136], buf[640]; // name (128 hex) + model + icon paths (127 each)
    HexOf(m.name, nameHex, sizeof(nameHex));
    std::string msg = "{\"type\":\"made\"";
    auto rev = g_remoteFormsRev.find(formId);
    sprintf_s(buf, ",\"fid\":\"%08X\",\"kind\":\"%s\",\"name\":\"%s\",\"base\":\"%08X\",\"ench\":\"%08X\",\"etype\":%u,"
              "\"charge\":%u,\"cost\":%u,\"stype\":%u,\"level\":%u,\"sflags\":%u,\"value\":%u,\"weight\":%.2f",
              m.id, m.kind, nameHex, m.base, m.enchId, m.etype, m.charge, m.cost, m.stype, m.level, m.sflags, m.value,
              (double)m.weight);
    msg += buf;
    if (rev != g_remoteFormsRev.end()) { // a copy we got from another player: name its origin
        sprintf_s(buf, ",\"orig\":%u,\"oid\":\"%08X\"", (UInt32)(rev->second >> 32), (UInt32)rev->second);
        msg += buf;
    }
    sprintf_s(buf, ",\"model\":\"%s\",\"icon\":\"%s\",\"fx\":[", m.model, m.icon);
    msg += buf;
    for (int i = 0; i < m.fxCount; ++i) {
        sprintf_s(buf, "%s[%u,%u,%u,%u,%u,%u]", i ? "," : "", m.fx[i].code, m.fx[i].mag, m.fx[i].area, m.fx[i].dur,
                  m.fx[i].range, m.fx[i].av);
        msg += buf;
    }
    msg += "]}\n";
    SendLine(msg.c_str());
    LogF("[MADE] your %s %08X \"%s\" described to the others (%d effects)", m.kind, m.id, m.name, m.fxCount);
}

static void AnnounceNewlyMade() {
    if (InterlockedExchange(&g_madeResetPending, 0)) {
        // Newcomers know none of our forms: keep only the copies we got from others.
        for (auto it = g_announced.begin(); it != g_announced.end();)
            if (g_remoteFormsRev.count(*it)) ++it; else it = g_announced.erase(it);
    }
    for (UInt32 id : g_madeLocal) EnsureAnnounced(id);
    g_madeLocal.clear();
}

// ---- making the form here
static EffectSetting* EffectSettingFor(UInt32 code) {
    char* map = *(char**)0x00B33508;
    if (!map) return nullptr;
    UInt32 buckets = *(UInt32*)(map + 4);
    char** table = *(char***)(map + 8);
    if (!buckets || !table) return nullptr;
    for (char* e = table[code % buckets]; e; e = *(char**)e)
        if (*(UInt32*)(e + 4) == code) return *(EffectSetting**)(e + 8);
    return nullptr;
}
static void SetGameString(BSStringT& s, const char* text) {
    size_t len = strlen(text);
    if (len > 0xFFF0) len = 0xFFF0;
    char* mem = (char*)kFormHeapAlloc((UInt32)len + 1);
    if (!mem) return;
    memcpy(mem, text, len);
    mem[len] = 0;
    if (s.m_data) ((void (__cdecl*)(void*))0x00401F20)(s.m_data);
    s.m_data = mem;
    s.m_dataLen = (UInt16)len;
    s.m_bufLen = (UInt16)len;
}
static void SetEffects(EffectItemList& list, const MadeForm& m) {
    ThisStdCall(0x00414C70, &list);                 // RemoveAllItems
    for (int i = 0; i < m.fxCount; ++i) {
        EffectSetting* setting = EffectSettingFor(m.fx[i].code);
        if (!setting) continue;
        EffectItem* it = (EffectItem*)kFormHeapAlloc(sizeof(EffectItem));
        if (!it) continue;
        ThisStdCall(0x00414790, it, setting);        // EffectItem(EffectSetting*)
        it->magnitude = m.fx[i].mag; it->area = m.fx[i].area; it->duration = m.fx[i].dur;
        it->range = m.fx[i].range; it->actorValueOrOther = m.fx[i].av;
        ThisStdCall(0x00414B90, &list, it);          // AddItem
    }
}
// First vanilla form of a type to clone from (spells of the right spell type, enchantments of the
// right enchant type, drinkable potions).
static TESForm* TemplateFormRaw(UInt8 type, UInt32 sub) {
    char* dh = *(char**)0x00B33A98;
    if (!dh) return nullptr;
    if (type == kFormType_Spell || type == kFormType_Enchantment) {
        for (RawNode* n = (RawNode*)(dh + (type == kFormType_Spell ? 0x2C : 0x24)); n; n = n->next) {
            TESForm* f = (TESForm*)n->item;
            if (!f || f->typeID != type || (f->refID >> 24) == 0xFF) continue;
            if (type == kFormType_Spell && ((SpellItem*)f)->spellType != sub) continue;
            if (type == kFormType_Enchantment && ((EnchantmentItem*)f)->enchantType != sub) continue;
            if (FormEffectsRaw(f) && FormEffectsRaw(f)->effectList.effectItem && !FormEffectsRaw(f)->effectList.effectItem->scriptEffectInfo)
                return f;
        }
        return nullptr;
    }
    char* head = *(char**)dh;
    int guard = 0;
    for (TESForm* o = head ? *(TESForm**)(head + 4) : nullptr; o && guard < 200000; o = *(TESForm**)((char*)o + 0x20), ++guard)
        if (o->typeID == type && (o->refID >> 24) != 0xFF && !(((AlchemyItem*)o)->moreFlags & 2)) return o;
    return nullptr;
}
static TESForm* TemplateForm(UInt8 type, UInt32 sub) {
    __try { return TemplateFormRaw(type, sub); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static TESForm* CloneFormOf(TESForm* src) {
    UInt32 id;
    __try { id = CloneBaseRaw(src); }
    __except (EXCEPTION_EXECUTE_HANDLER) { id = 0; }
    return id ? kLookupFormByID(id) : nullptr;
}
static bool FinishMadeRaw(TESForm* f, const MadeForm& m, TESForm* ench) {
    if (strcmp(m.kind, "potion") == 0) {
        auto* a = (AlchemyItem*)f;
        SetEffects(a->magicItem.list, m);
        SetGameString(a->magicItem.name, m.name);
        if (m.model[0]) { char p[128]; strcpy_s(p, m.model); for (char* c = p; *c; ++c) if (*c == '/') *c = '\\'; a->model.SetModelPath(p); }
        if (m.icon[0]) { char p[128]; strcpy_s(p, m.icon); for (char* c = p; *c; ++c) if (*c == '/') *c = '\\'; SetGameString(a->icon.ddsPath, p); }
        a->weight.weight = m.weight;
        a->goldValue = m.value;
        a->moreFlags = (m.sflags & 2) | 1; // no auto-calc: keep the given effects and value
        return true;
    }
    if (strcmp(m.kind, "spell") == 0) {
        auto* sp = (SpellItem*)f;
        SetEffects(sp->magicItem.list, m);
        SetGameString(sp->magicItem.name, m.name);
        sp->spellType = m.stype; sp->magickaCost = m.cost; sp->masteryLevel = m.level; sp->spellFlags = m.sflags | 1;
        return true;
    }
    // enchanted item: the clone of the base item gets the remade enchantment and the name
    TESEnchantableForm* e = EnchantableRaw(f);
    if (!e || !ench) return false;
    auto* en = (EnchantmentItem*)ench;
    SetEffects(en->magicItem.list, m);
    SetGameString(en->magicItem.name, m.name);
    en->enchantType = m.etype;
    *(UInt32*)((char*)en + 0x38) = m.charge;
    *(UInt32*)((char*)en + 0x3C) = m.cost;
    *(UInt8*)((char*)en + 0x40) = (UInt8)(m.sflags | 1);
    e->enchantItem = en;
    e->enchantment = (UInt16)m.level;
    SetGameString(((TESFullName*)((char*)f + 0x24))->name, m.name);
    if (f->typeID == kFormType_Weapon) ((TESObjectWEAP*)f)->value.value = m.value;
    else if (f->typeID == kFormType_Armor) ((TESObjectARMO*)f)->value.value = m.value;
    else ((TESObjectCLOT*)f)->value.value = m.value;
    return true;
}
static bool FinishMade(TESForm* f, const MadeForm& m, TESForm* ench) {
    __try { return FinishMadeRaw(f, m, ench); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void ApplyQueuedMade() {
    std::vector<MadeForm> pending;
    EnterCriticalSection(&g_lock);
    pending.swap(g_madeQueue);
    LeaveCriticalSection(&g_lock);
    for (auto& m : pending) {
        UInt64 key = PeerKey(m.peer, m.id);
        auto known = g_remoteForms.find(key);
        if (known != g_remoteForms.end() && kLookupFormByID(known->second)) continue;
        // A copy of something made here, or already remade from its origin: reuse it.
        if (m.orig && m.origId) {
            UInt32 local = m.orig == g_myId ? m.origId : MapRemoteForm(m.orig, m.origId);
            if (local && kLookupFormByID(local)) { g_remoteForms[key] = local; continue; }
        }
        TESForm* made = nullptr;
        TESForm* ench = nullptr;
        if (strcmp(m.kind, "ench") == 0) {
            TESForm* base = kLookupFormByID(m.base);
            TESForm* enchSrc = TemplateForm(kFormType_Enchantment, m.etype);
            if (!base || !EnchantableRaw(base) || !enchSrc) {
                LogF("[MADE] cannot remake %s %08X of player %u: base %08X %s", m.kind, m.id, m.peer, m.base,
                     base ? "has no enchantment slot" : "unknown here");
                continue;
            }
            ench = CloneFormOf(enchSrc);
            made = ench ? CloneFormOf(base) : nullptr;
        } else {
            TESForm* src = TemplateForm(strcmp(m.kind, "potion") == 0 ? kFormType_AlchemyItem : kFormType_Spell, m.stype);
            made = src ? CloneFormOf(src) : nullptr;
        }
        if (!made || !FinishMade(made, m, ench)) {
            LogF("[MADE] could not remake %s %08X of player %u (\"%s\")", m.kind, m.id, m.peer, m.name);
            continue;
        }
        g_remoteForms[key] = made->refID;
        g_remoteFormsRev[made->refID] = key;
        g_announced.insert(made->refID); // never described back as ours
        LogF("[MADE] %s \"%s\" of player %u remade here as %08X (%d effects)", m.kind, m.name, m.peer, made->refID, m.fxCount);
    }
}

static void __cdecl OlanInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    LogF("[CRASH] invalid CRT parameter (buffer too small?) during step '%s'; continuing", g_step);
}
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter = nullptr;
// v0.55: whose update crashed? Pointers to actors found in the registers and on the stack (vtables
// 0x00A6FC9C Character, 0x00A73A0C PlayerCharacter), and the last details kept in memory.
static UInt32 ActorIdAt(UInt32 p) {
    __try {
        if (p < 0x10000 || (p & 3)) return 0;
        UInt32 vt = *(UInt32*)p;
        return vt == 0x00A6FC9C || vt == 0x00A73A0C ? ((TESForm*)p)->refID : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static UInt32 StackWord(UInt32* sp, int i) {
    __try { return sp[i]; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static void LogCrashActors(CONTEXT* c) {
    UInt32 seen[12];
    int n = 0;
    UInt32 regs[7] = {c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp};
    for (int i = -7; i < 512 && n < 12; ++i) {
        UInt32 id = ActorIdAt(i < 0 ? regs[i + 7] : StackWord((UInt32*)c->Esp, i));
        if (!id || std::find(seen, seen + n, id) != seen + n) continue;
        seen[n++] = id;
        const char* what = id == 0x14 ? "the player" : "an NPC";
        for (int s = 0; s < kMaxPeers; ++s)
            if (g_slots[s].used && SlotAvatarId(s) == id) what = "the AVATAR of another player";
        if (i < 0) LogF("[CRASH] actor %08X in a register: %s", id, what);
        else LogF("[CRASH] actor %08X on the stack (+%X): %s", id, i * 4, what);
    }
    if (!n) WriteLog("[CRASH] no actor found on the stack");
}
static void LogRecent() {
    LONG next = g_recentNext;
    for (LONG i = next > 64 ? next - 64 : 0; i < next; ++i) LogF("[LAST] %s", g_recent[(UInt32)i % 64]);
}
static bool g_crashFilterSet = false;
static LONG WINAPI OlanCrashFilter(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord) {
        void* addr = ep->ExceptionRecord->ExceptionAddress;
        HMODULE mod = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)addr, &mod) && mod) {
            GetModuleFileNameA(mod, name, MAX_PATH);
            const char* base = strrchr(name, '\\');
            if (base) memmove(name, base + 1, strlen(base));
        }
        CONTEXT* c = ep->ContextRecord;
        LogF("[CRASH] exception %08X at %p (%s+%08X) during step '%s'", ep->ExceptionRecord->ExceptionCode, addr, name,
             mod ? (UInt32)((char*)addr - (char*)mod) : 0, g_step);
        if (c) LogF("[CRASH] eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X", c->Eax, c->Ebx,
                    c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
        if (ep->ExceptionRecord->NumberParameters >= 2)
            LogF("[CRASH] access %s at %08X", ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                 (UInt32)ep->ExceptionRecord->ExceptionInformation[1]);
        static bool s_detailed = false;
        if (!s_detailed && c) {
            s_detailed = true;
            __try { LogCrashActors(c); LogRecent(); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        // A few return addresses from the stack, to see who called the faulting code.
        __try {
            // v0.34: the plugin's own addresses are listed too (OLAN+offset), and the raw top of the stack.
            HMODULE self = nullptr;
            MODULEINFO mi = {};
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)&OlanCrashFilter, &self) && self)
                GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof(mi));
            UInt32 selfLo = (UInt32)(uintptr_t)mi.lpBaseOfDll, selfHi = selfLo + mi.SizeOfImage;
            UInt32* sp = (UInt32*)(c ? c->Esp : 0);
            char line[400] = "[CRASH] stack:";
            for (int i = 0; sp && i < 64 && strlen(line) < 340; ++i) {
                UInt32 v = sp[i];
                if (v >= 0x00401000 && v < 0x00B40000) { char b[12]; sprintf_s(b, " %08X", v); strcat_s(line, b); }
                else if (selfLo && v >= selfLo && v < selfHi) { char b[24]; sprintf_s(b, " OLAN+%05X", v - selfLo); strcat_s(line, b); }
            }
            WriteLog(line);
            char raw[200] = "[CRASH] top of stack:";
            for (int i = 0; sp && i < 8; ++i) { char b[12]; sprintf_s(b, " %08X", sp[i]); strcat_s(raw, b); }
            WriteLog(raw);
            PlayerCharacter* player = *kThePlayerAddr;
            if (player) LogF("[CRASH] player object %08X vtable %08X (expected %08X)", (UInt32)(uintptr_t)player,
                             *(UInt32*)player, 0x00A73A0Cu);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return g_prevFilter ? g_prevFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

// v0.47: avatar copies that no player uses any more. The avatar is a real reference, so it is
// stored in every save made while the other player is there. It was only looked for in the
// player's own cell, once after the load, and since 0.41 its base carries the player's name, so
// it was not recognised at all: the model of a player who had left stayed in the world. All
// loaded cells are swept now, after a load and every 3 s, connected or not.
static int LoadedCells(TESObjectREFR* player, TESObjectCELL** cells, int max) {
    TESObjectCELL* cell = player->parentCell;
    if (!cell || max < 1) return 0;
    int n = 0;
    void* tes = *kTESAddr;
    UInt8* grid = tes ? *reinterpret_cast<UInt8**>(static_cast<UInt8*>(tes) + 0x08) : nullptr;
    UInt32 size = grid ? *reinterpret_cast<UInt32*>(grid + 0x0C) : 0;
    UInt8* entries = grid ? *reinterpret_cast<UInt8**>(grid + 0x10) : nullptr;
    if ((cell->flags0 & TESObjectCELL::kFlags0_Interior) || !entries || size == 0 || size > 11) cells[n++] = cell;
    else for (UInt32 i = 0; i < size * size && n < max; ++i) {
        TESObjectCELL* c = *reinterpret_cast<TESObjectCELL**>(entries + i * 8);
        if (c) cells[n++] = c;
    }
    return n;
}
static std::map<UInt32, int> g_sweepTries; // ref -> removals tried (forgotten at each load)
static DWORD g_sweepTick = 0;
// A copy placed with PlaceAtMe that no slot has adopted yet must not be taken for a leftover.
static bool AvatarSpawnPending() {
    if (g_spawnBase || g_cloneBase) return true;
    for (int i = 0; i < kMaxPeers; ++i)
        if (g_slots[i].used && i != g_curSlot && (g_slots[i].ctx.m_g_spawnBase || g_slots[i].ctx.m_g_cloneBase)) return true;
    return false;
}
static int FindLeftoverAvatarsRaw(TESObjectREFR* player, bool icons, UInt32* out, int max) {
    TESObjectCELL* cells[121];
    int nc = LoadedCells(player, cells, 121), n = 0;
    for (int i = 0; i < nc; ++i) {
        for (TESObjectCELL::ObjectListEntry* e = &cells[i]->objectList; e && n < max; e = e->next) {
            TESObjectREFR* r = e->refr;
            if (!r || (r->refID >> 24) != 0xFF || (r->flags & TESForm::kFormFlags_Deleted)) continue;
            if (r->typeID == kFormType_ACHR) {
                if (IsAvatarRef(r->refID) || g_npcHostOf.count(r->refID) || !IsAvatarBase(r)) continue;
                // Between loads, a reference of the configured base itself (not our own copy of it)
                // is removed only if this session adopted it: the base may be used by the game.
                bool ownBase = r->baseForm && (r->baseForm->refID >> 24) == 0xFF;
                if (!icons && !ownBase && !g_knownClones.count(r->refID)) continue;
                out[n++] = r->refID;
            } else if (icons && r->typeID == kFormType_REFR && r->baseForm &&
                       (r->baseForm->refID == g_cfgIconTalk || r->baseForm->refID == g_cfgIconTrade ||
                        (g_cfgIconPlayer && r->baseForm->refID == g_cfgIconPlayer))) {
                out[n++] = r->refID; // v0.25 icon, v0.38 marker: placed in the previous game
            }
        }
    }
    return n;
}
static int FindLeftoverAvatars(TESObjectREFR* player, bool icons, UInt32* out, int max) {
    __try { return FindLeftoverAvatarsRaw(player, icons, out, max); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static void SweepLeftoverAvatars(bool afterLoad) {
    g_step = "SweepLeftoverAvatars";
    TESObjectREFR* player = GetPlayerRef();
    if (!player) return;
    if (afterLoad) g_sweepTries.clear();
    else if (AvatarSpawnPending()) return;
    UInt32 found[32];
    int n = FindLeftoverAvatars(player, afterLoad, found, 32);
    for (int i = 0; i < n; ++i) {
        TESForm* f = kLookupFormByID(found[i]);
        if (!f || (f->flags & TESForm::kFormFlags_Deleted)) continue;
        TESObjectREFR* r = static_cast<TESObjectREFR*>(f);
        if (f->typeID == kFormType_ACHR && !SafeToDisable(r)) continue; // a menu or a line refers to it: next sweep
        int& tries = g_sweepTries[found[i]];
        if (tries >= 3) continue; // the game keeps it: leave it alone until the next load
        ++tries;
        RunOnRef(r, "Disable");
        RunOnRef(r, "MarkForDelete");
        if (tries == 1)
            LogF(afterLoad ? "[AVATAR] Removed old avatar copy %08X saved in this game"
                           : "[AVATAR] Removed avatar copy %08X that no player uses any more", found[i]);
    }
}

// Runs every frame on the game thread (xOBSE main-loop task).
static void RemoveAutoAvatarDisconnected() { if (g_avatarAuto) RemoveAutoAvatar("disconnected"); }
static void HideAvatarConnectionLost() { HideAvatar("connection lost"); }
static void ResetAvatarAfterLoad() {
    g_avatarHidden = false; // the loaded save has its own enable state
    g_avatarIconRef = 0; g_avatarIconKind = 0; g_avatarIconTick = 0; // v0.25: placed in the previous game
    ResetAvatarActionState(false);
    if (g_avatarAuto) { g_boundActorRef = 0; g_avatarAuto = false; } // created in the previous game
    g_horseRef = g_horseBase = g_horseSpawnBase = 0; // belonged to the previous game
    g_horseMount = 0;
    g_horseLeaveTick = 0;
    g_spawnBase = 0;
    g_spawnTick = 0;
    g_cloneBase = 0;
    g_moveToStreak = 0;
    g_avatarCloneBase = 0; // copies of the base belong to the save they were made in
    g_lookAppliedVersion = 0;
    g_appliedEquipVersion = 0;
    g_needMoveTo = true;
}

// v0.32: in a window, the game keeps the mouse captured and hidden when another window has the focus
// (ClipCursor + hidden cursor). While our process is not in the foreground, free and show the cursor;
// give it back the way it was when the game window is active again.
#pragma comment(lib, "user32.lib")
static int g_cursorShows = 0;
static void UpdateBackgroundCursor() {
    static DWORD s_lastLook = 0;
    DWORD now = GetTickCount();
    if ((DWORD)(now - s_lastLook) < 100) return; // v0.33: 10 looks a second are plenty
    s_lastLook = now;
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    bool ours = pid == GetCurrentProcessId();
    if (!ours && !g_cursorShows) {
        ClipCursor(nullptr);
        int c = ShowCursor(TRUE);
        ++g_cursorShows;
        while (c < 0 && g_cursorShows < 16) { c = ShowCursor(TRUE); ++g_cursorShows; }
    } else if (ours && g_cursorShows) {
        while (g_cursorShows > 0) { ShowCursor(FALSE); --g_cursorShows; }
    }
}

// ---- v0.40 HUD badge above every other player. A tile tree is read from
// Data\Menus\OblivionLAN\marker.xml under the menu root (Tile::ReadXML 0x590420; InterfaceManager
// 0x582160(0,1), menuRoot at +0x68), one per avatar slot, and moved every frame to the avatar's head
// projected on the screen with the world camera (SceneGraph 0xB333CC, camera +0xDC; NiAVObject world
// rotation +0x64, translation +0x88; NiCamera frustum +0xEC l,r,t,b,n,f; viewport +0x110 l,r,t,b).
// The camera axes are taken from the rotation columns by comparing them with the player's heading
// and the world's up, so no assumption is made on Gamebryo's column convention.
static Tile* g_hudTiles[kMaxPeers] = {};
static UInt32 g_hudTilePeer[kMaxPeers] = {};
static char g_hudTileLabel[kMaxPeers][40] = {};   // v0.54: text shown on each badge
static DWORD g_hudLabelTick[kMaxPeers] = {};
static float g_hudRootW = 0, g_hudRootH = 0;
static DWORD g_hudLogTick = 0;
static Tile* MenuRootTile() {
    void* mgr = ((void* (__cdecl*)(bool, bool))0x00582160)(false, true);
    return mgr ? *(Tile**)((char*)mgr + 0x68) : nullptr;
}
static void TileSetFloat(Tile* t, UInt32 id, float v) { UInt32 bits; memcpy(&bits, &v, 4); ThisStdCall(0x0058CEB0, t, id, bits); }
static void TileSetString(Tile* t, UInt32 id, const char* v) { ThisStdCall(0x0058CED0, t, id, v); }
static Tile* TileChild(Tile* t, const char* name) {
    for (Tile::RefList::Node* n = t ? t->childList.start : nullptr; n; n = n->next)
        if (n->data && n->data->name.m_data && _stricmp(n->data->name.m_data, name) == 0) return n->data;
    return nullptr;
}
static bool TileGetFloat(Tile* t, UInt32 id, float* out) {
    for (Tile::ValueList::Node* n = t ? t->valueList.start : nullptr; n; n = n->next)
        if (n->data && n->data->id == id) { *out = n->data->num; return true; }
    return false;
}
static float Dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
// World point -> screen fraction (x 0..1 left to right, y 0..1 top to bottom). False if behind the camera.
static bool WorldToScreenRaw(const float* p, float* sx, float* sy) {
    char* sg = *(char**)0x00B333CC;
    if (!sg) return false;
    char* cam = *(char**)(sg + 0xDC);
    if (!cam) return false;
    const float* R = (const float*)(cam + 0x64);
    const float* C = (const float*)(cam + 0x88);
    const float* fr = (const float*)(cam + 0xEC);
    const float* vp = (const float*)(cam + 0x110);
    float col[3][3] = {{R[0], R[3], R[6]}, {R[1], R[4], R[7]}, {R[2], R[5], R[8]}};
    // direction: the column closest to where the player looks; up: the column closest to the world's up.
    TESObjectREFR* player = GetPlayerRef();
    float yaw = player ? player->rotZ : 0.0f;
    float fwd[3] = {sinf(yaw), cosf(yaw), 0.0f};
    int di = 0, ui = 2;
    float best = -2;
    for (int i = 0; i < 3; ++i) { float v = fabsf(Dot3(col[i], fwd)); if (v > best) { best = v; di = i; } }
    best = -2;
    for (int i = 0; i < 3; ++i) { if (i == di) continue; float v = fabsf(col[i][2]); if (v > best) { best = v; ui = i; } }
    float dir[3] = {col[di][0], col[di][1], col[di][2]};
    if (Dot3(dir, fwd) < 0) { dir[0] = -dir[0]; dir[1] = -dir[1]; dir[2] = -dir[2]; }
    float up[3] = {col[ui][0], col[ui][1], col[ui][2]};
    if (up[2] < 0) { up[0] = -up[0]; up[1] = -up[1]; up[2] = -up[2]; }
    float right[3] = {dir[1] * up[2] - dir[2] * up[1], dir[2] * up[0] - dir[0] * up[2], dir[0] * up[1] - dir[1] * up[0]};
    float d[3] = {p[0] - C[0], p[1] - C[1], p[2] - C[2]};
    float w = Dot3(d, dir);
    if (w < 1.0f) return false;
    float x = Dot3(d, right) / w, y = Dot3(d, up) / w;
    float nx = (x - fr[0]) / (fr[1] - fr[0]);
    float ny = (y - fr[3]) / (fr[2] - fr[3]);
    float vx = vp[0] + nx * (vp[1] - vp[0]), vy = vp[3] + ny * (vp[2] - vp[3]);
    if (!std::isfinite(vx) || !std::isfinite(vy)) return false;
    *sx = vx;
    *sy = 1.0f - vy;
    return true;
}
static bool WorldToScreen(const float* p, float* sx, float* sy) {
    __try { return WorldToScreenRaw(p, sx, sy); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// v0.55: where and why the engine failed. On a tester's PC "engine error" was all the log said, and
// the badges and subtitles stayed off for the whole game: now the step and address are written, and they
// are tried again (three times in all).
static const char* volatile g_hudStep = "idle";
static int HudFail(EXCEPTION_POINTERS* ep, const char* what) {
    static int s_logged = 0;
    if (s_logged++ < 12)
        LogF("[HUD] %s failed: exception %08X at %p during '%s'", what, ep ? ep->ExceptionRecord->ExceptionCode : 0,
             ep ? ep->ExceptionRecord->ExceptionAddress : nullptr, g_hudStep);
    return EXCEPTION_EXECUTE_HANDLER;
}
// The engine is not asked to read a file that is not there.
static bool MenuFileThere(const char* path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }
static int g_hudFails = 0;
static DWORD g_hudFailTick = 0;
static Tile* MakeHudTile(int slot) {
    Tile* root = MenuRootTile();
    if (!root) return nullptr;
    g_hudStep = "reading marker.xml";
    Tile* t = !MenuFileThere("data\\menus\\OblivionLAN\\marker.xml") ? nullptr
            : (Tile*)ThisStdCall(0x00590420, root, "data\\menus\\OblivionLAN\\marker.xml");
    g_hudStep = "after reading marker.xml";
    if (!t) {
        g_hudMarkerState = -1;
        WriteLog("[HUD] Data\\Menus\\OblivionLAN\\marker.xml could not be read: no badge, the 3D marker is used instead");
        return nullptr;
    }
    if (!g_hudRootW && (!TileGetFloat(root, kTileValue_width, &g_hudRootW) || !TileGetFloat(root, kTileValue_height, &g_hudRootH) || g_hudRootW < 1 || g_hudRootH < 1)) {
        g_hudRootW = 1024; g_hudRootH = 768; // no size on the root: the usual UI canvas
    }
    g_hudMarkerState = 1;
    LogF("[HUD] badge %d made under the menu root (canvas %.0f x %.0f)", slot, (double)g_hudRootW, (double)g_hudRootH);
    return t;
}
static void UpdateHudMarkersRaw() {
    bool show = g_cfgHudMarker && g_hudMarkerState >= 0 && g_inGame && g_socket != INVALID_SOCKET && !IsMenuModeSafe();
    for (int i = 0; i < kMaxPeers; ++i) {
        Tile* t = g_hudTiles[i];
        bool want = false;
        float sx = 0, sy = 0;
        UInt32 peer = 0;
        if (show && g_slots[i].used) {
            peer = g_slots[i].peer;
            UInt32 ref = i == g_curSlot ? g_boundActorRef : g_slots[i].ctx.m_g_boundActorRef;
            bool hidden = i == g_curSlot ? g_avatarHidden : g_slots[i].ctx.m_g_avatarHidden;
            TESObjectREFR* a = ref && !hidden ? LookupActor(ref) : nullptr;
            float* pos = a && a->niNode ? a->GetPos() : nullptr;
            if (pos) {
                float head[3] = {pos[0], pos[1], pos[2] + 135.0f};
                want = WorldToScreen(head, &sx, &sy) && sx > -0.05f && sx < 1.05f && sy > -0.05f && sy < 1.05f;
            }
        }
        if (want) {
            if (!t) { t = MakeHudTile(i); if (!t) return; g_hudTiles[i] = t; g_hudTilePeer[i] = 0; g_hudTileLabel[i][0] = 0; }
            // v0.54: the name is read again every second, not only when the badge changes player. A
            // badge made before the player's name was known kept showing the player's number.
            DWORD tnow = GetTickCount();
            if (g_hudTilePeer[i] != peer || (DWORD)(tnow - g_hudLabelTick[i]) > 1000) {
                g_hudTilePeer[i] = peer;
                g_hudLabelTick[i] = tnow;
                char label[40] = "";
                if (g_cfgHudMarkerName) {
                    EnterCriticalSection(&g_lock);
                    PeerState* ps = FindPeer(peer, false);
                    if (ps && ps->name[0]) strcpy_s(label, ps->name);
                    LeaveCriticalSection(&g_lock);
                    if (!label[0]) sprintf_s(label, "Player %u", peer);
                }
                if (strcmp(label, g_hudTileLabel[i]) != 0) {
                    strcpy_s(g_hudTileLabel[i], label);
                    Tile* text = TileChild(t, "OLAN_marker_text");
                    if (text) TileSetString(text, kTileValue_string, label);
                    LogF("[HUD] badge of player %u reads \"%s\"", peer, label);
                }
            }
            TileSetFloat(t, kTileValue_x, sx * g_hudRootW);
            TileSetFloat(t, kTileValue_y, sy * g_hudRootH);
            TileSetFloat(t, kTileValue_visible, 2.0f);
            DWORD now = GetTickCount();
            if ((DWORD)(now - g_hudLogTick) > 5000) { g_hudLogTick = now; LogV("[HUD] badge of player %u at %.2f, %.2f of the screen", peer, (double)sx, (double)sy); }
        } else if (t) {
            TileSetFloat(t, kTileValue_visible, 1.0f);
        }
    }
}
static void UpdateHudMarkers() {
    if (g_hudMarkerState < 0 && g_hudFails > 0 && g_hudFails < 3 && (DWORD)(GetTickCount() - g_hudFailTick) > 20000)
        g_hudMarkerState = 0;
    g_hudStep = "badge update";
    __try { UpdateHudMarkersRaw(); }
    __except (HudFail(GetExceptionInformation(), "badge update")) {
        ++g_hudFails;
        g_hudFailTick = GetTickCount();
        g_hudMarkerState = -1;
        WriteLog(g_hudFails < 3 ? "[HUD] badges tried again in 20 s" : "[HUD] badges off: the 3D marker is used instead");
    }
}

// ---- v0.45 subtitle of the other players' NPC lines: one text tile under the menu root
// (Data\Menus\OblivionLAN\subtitle.xml), centred, shown for a time that grows with the text. If the
// XML cannot be read the line goes to the corner messages (QueueUIMessage 0x57ACC0).
static Tile* g_subTile = nullptr;
static int g_subState = 0;           // 0 not made yet, 1 made, -1 no tile: corner message instead
static bool g_subVisible = false;
static DWORD g_subUntil = 0;
static char g_subPending[470] = "";  // text waiting to be drawn (ShowSubtitle), drawn by UpdateSubtitle
static bool g_subHasPending = false;
static DWORD g_subPendingMs = 0;
static void ShowSubtitle(const char* name, const char* text) {
    if (name && name[0]) sprintf_s(g_subPending, "%s: %s", name, text);
    else strcpy_s(g_subPending, text);
    DWORD ms = 1500 + (DWORD)strlen(g_subPending) * 65;
    g_subPendingMs = ms < 3000 ? 3000 : (ms > 12000 ? 12000 : ms);
    g_subHasPending = true;
}
static void UpdateSubtitleRaw() {
    DWORD now = GetTickCount();
    if (!g_inGame || g_socket == INVALID_SOCKET) {
        g_subHasPending = false;
        if (g_subVisible && g_subTile) { TileSetFloat(g_subTile, kTileValue_visible, 1.0f); g_subVisible = false; }
        return;
    }
    if (g_subHasPending) {
        if (g_subState == 0) {
            Tile* root = MenuRootTile();
            if (!root) return; // tried again at the next frame
            g_hudStep = "reading subtitle.xml";
            Tile* t = !MenuFileThere("data\\menus\\OblivionLAN\\subtitle.xml") ? nullptr
                    : (Tile*)ThisStdCall(0x00590420, root, "data\\menus\\OblivionLAN\\subtitle.xml");
            g_hudStep = "after reading subtitle.xml";
            if (t && TileChild(t, "OLAN_subtitle_text")) {
                g_subTile = t;
                g_subState = 1;
                if (!g_hudRootW && (!TileGetFloat(root, kTileValue_width, &g_hudRootW) || !TileGetFloat(root, kTileValue_height, &g_hudRootH) || g_hudRootW < 1 || g_hudRootH < 1)) {
                    g_hudRootW = 1024; g_hudRootH = 768;
                }
                LogF("[SUB] subtitle tile made under the menu root (canvas %.0f x %.0f)", (double)g_hudRootW, (double)g_hudRootH);
            } else {
                g_subState = -1;
                WriteLog("[SUB] Data\\Menus\\OblivionLAN\\subtitle.xml could not be read: the lines are shown as corner messages instead");
            }
        }
        g_subHasPending = false;
        if (g_subState == 1) {
            TileSetString(TileChild(g_subTile, "OLAN_subtitle_text"), kTileValue_string, g_subPending);
            TileSetFloat(g_subTile, kTileValue_x, g_hudRootW * 0.5f);
            TileSetFloat(g_subTile, kTileValue_y, g_hudRootH * (float)g_cfgSubtitleY / 100.0f);
            TileSetFloat(g_subTile, kTileValue_visible, 2.0f);
            g_subVisible = true;
            g_subUntil = now + g_subPendingMs;
        } else {
            char shortText[256];
            strncpy_s(shortText, g_subPending, _TRUNCATE);
            ((bool (__cdecl*)(const char*, UInt32, UInt32, float))0x0057ACC0)(shortText, 0, 1, (float)g_subPendingMs / 1000.0f);
        }
    }
    if (g_subVisible && (int)(now - g_subUntil) >= 0) {
        TileSetFloat(g_subTile, kTileValue_visible, 1.0f);
        g_subVisible = false;
    }
}
static void UpdateSubtitle() {
    static int s_fails = 0;
    static DWORD s_failTick = 0;
    if (g_subState < 0 && s_fails > 0 && s_fails < 3 && (DWORD)(GetTickCount() - s_failTick) > 20000) g_subState = 0;
    g_hudStep = "subtitle update";
    __try { UpdateSubtitleRaw(); }
    __except (HudFail(GetExceptionInformation(), "subtitle update")) {
        ++s_fails;
        s_failTick = GetTickCount();
        g_subState = -1; g_subVisible = false; g_subHasPending = false;
        WriteLog("[SUB] corner messages are used instead");
    }
}

// v0.34: a client crashed in the engine calling through the player's vtable, whose pointer read
// 00A73A11 instead of 00A73A0C (one byte changed). The pointer is checked before and after the
// plugin's work each frame: a change is logged with the step that preceded it, and repaired.
static const UInt32 kVtbl_PlayerCharacter = 0x00A73A0C;
static int g_playerRepairs = 0;
static void CheckPlayerObject(const char* where) {
    PlayerCharacter* player = *kThePlayerAddr;
    if (!player) return;
    UInt32 vt = *(UInt32*)player;
    if (vt == kVtbl_PlayerCharacter) return;
    *(UInt32*)player = kVtbl_PlayerCharacter;
    if (++g_playerRepairs <= 20)
        LogF("[CRASH?] player object vtable read %08X (expected %08X) %s, last step '%s': repaired (%d)", vt,
             kVtbl_PlayerCharacter, where, g_step, g_playerRepairs);
}

static void OnTickWork() {
    CheckPlayerObject("before the plugin's work");
    UpdateBackgroundCursor();
    Step("HUD");
    UpdateHudMarkers(); // v0.40: also hides the badges when not in game or not connected
    UpdateSubtitle();   // v0.45: the other players' NPC lines
    if (!g_crashFilterSet) {
        g_crashFilterSet = true;
        g_prevFilter = SetUnhandledExceptionFilter(OlanCrashFilter);
        _set_invalid_parameter_handler(OlanInvalidParameter);
        WriteLog("[LOAD] crash logger armed");
    }
    Step("handlers");
    if (!g_deathHandlerRegistered) TryRegisterDeathHandler();
    if (!g_damageHandlerRegistered) TryRegisterDamageHandler();
    if (!g_castHandlerRegistered) TryRegisterCastHandler();
    if (!g_activateHandlerRegistered || !g_dropHandlerRegistered) TryRegisterObjectHandlers();
    if (!g_madeHandlersRegistered) TryRegisterMadeHandlers();
    if (g_inGame && g_leftoverScanPending) {
        g_leftoverScanPending = false;
        SweepLeftoverAvatars(true);
        CoopAfterLoad(); // v0.49
        RemoveLeftoverCopies();
        g_sweepTick = GetTickCount();
    } else if (g_inGame && (DWORD)(GetTickCount() - g_sweepTick) > 3000) {
        g_sweepTick = GetTickCount();
        SweepLeftoverAvatars(false); // v0.47: also when not connected (a save loaded alone)
    }
    if (g_inGame && g_socket == INVALID_SOCKET) {
        static bool s_cleaned = false;
        if (!s_cleaned) { ForEachAvatar(RemoveAutoAvatarDisconnected); ReleaseWeather(); CoopOffline(); s_cleaned = true; }
        AutoReconnect(GetTickCount());
        if (g_socket == INVALID_SOCKET) return;
        s_cleaned = false;
    }
    if (!g_inGame || g_socket == INVALID_SOCKET) return;
    if (!InterlockedCompareExchange(&g_readerAlive, 0, 0) && g_reader) {
        WriteLog("[NET] Connection lost; reconnecting automatically (OLANDisconnect to stop)");
        ForEachAvatar(HideAvatarConnectionLost);
        ReleaseAllNpcs("connection lost");
        Disconnect();
        g_wantConnection = true;
        return;
    }
    DWORD now = GetTickCount();
    Step("PollLocalAction"); PollLocalAction();
    Step("UpdatePvp"); UpdatePvp(now);
    Step("CheckTwoHosts"); CheckTwoHosts(now); // v0.55
    Step("UpdateAvatarDetection"); UpdateAvatarDetection(now); // v0.54
    Step("UpdateDowned"); UpdateDowned(now);
    Step("UpdateWaitAgree"); UpdateWaitAgree(now);
    Step("ResolveSpokenLines"); ResolveSpokenLines();
    Step("PollDialogueText"); PollDialogueText();
    Step("ProcessLocalObjects"); ProcessLocalObjects(now);
    Step("send");
    if ((DWORD)(now - g_lastSendTick) >= g_cfgSendMs) {
        g_lastSendTick = now;
        UdpHandshake(now);
        if (!SendPlayerState() || !SendEquipmentIfNeeded(now) || !CheckLocalQuests(now) || !SendLookIfNeeded(now) ||
            !SendWorld(now) || !SendSheetIfNeeded(now) || !SendQuestCatchUp() || !SendSpeech() || !SendDifficulty(now)) {
            WriteLog("[NET ERROR] Send failed; disconnecting"); Disconnect(); g_wantConnection = true; return;
        }
        static DWORD s_versionTick = 0;
        if ((DWORD)(now - s_versionTick) >= 2000) { s_versionTick = now; CheckVersions(); CheckMods(); }
        SendModsIfNeeded(); // v0.52
        UpdateSceneWatchdog(now); // v0.53
    }
    CheckPlayerObject("after the send step");
    Step("UpdateClaims"); UpdateClaims(now);
    Step("SendNpcSnapshot");
    if (!SendNpcSnapshot(now) || !SendClaimSnapshot(now)) { WriteLog("[NET ERROR] Send failed; disconnecting"); Disconnect(); g_wantConnection = true; return; }
    Step("ApplyNpcSnapshot"); ApplyNpcSnapshot(now, g_hostSnap, true); ApplyNpcSnapshot(now, g_claimSnap, false);
    if (g_cfgNpcRole == kNpc_Client) SaveCopyList(now);
    Step("ApplyQueuedDeaths"); ApplyQueuedDeaths(); RetryPendingDeaths(now);
    Step("ApplyQueuedSpeech"); ApplyQueuedSpeech(); ApplyDifficulty();
    Step("PendingDeletes"); ProcessPendingDeletes(); VerifyKills(now); ProcessPendingRebuilds(now);
    Step("ApplyQueuedDamage"); ApplyQueuedDamage(now);
    Step("ApplyQueuedCasts"); ApplyQueuedCasts();
    Step("UpdateWeaponJobs"); UpdateWeaponJobs(now);
    Step("UpdateArrowJobs"); UpdateArrowJobs(now);
    Step("ApplyQueuedQuests"); ApplyQueuedQuests();
    Step("ApplyWorld"); ApplyWorld(now);
    Step("AnnounceNewlyMade"); AnnounceNewlyMade();
    Step("ApplyQueuedMade"); ApplyQueuedMade();
    Step("ApplyRemoteObjects"); ApplyRemoteObjects(now);
    Step("RunAvatars"); RunAvatars(now);
    CheckPlayerObject("after the plugin's work");
}
static void OnTick() {
    PerfBegin();
    OnTickWork();
    PerfEnd();
    g_step = "engine (between plugin ticks)";
}

// v0.55: two PCs with [NPC] Role=host. Each ignored the other's NPCs, so an enemy of one screen hurt
// the avatar there, the damage was sent, and the other player was hit by somebody who was not on
// their screen (testers' logs of 0.52: the fresh ini says Role=host, and it had replaced the client's).
// The PC that does not run the server follows the other one until the game is closed; the ini is not touched.
static void CornerMessageRaw(const char* text, float seconds) {
    ((bool (__cdecl*)(const char*, UInt32, UInt32, float))0x0057ACC0)(text, 0, 1, seconds);
}
static void CornerMessage(const char* text, float seconds) {
    __try { CornerMessageRaw(text, seconds); }
    __except (EXCEPTION_EXECUTE_HANDLER) { LogF("[HUD] could not show the message: %s", text); }
}
static void CheckTwoHosts(DWORD now) {
    if (!g_twoHosts) return;
    if (g_cfgNpcRole != kNpc_Host) { InterlockedExchange(&g_twoHosts, 0); return; }
    if (IsMenuModeSafe()) return; // the message would not be seen
    InterlockedExchange(&g_twoHosts, 0);
    static DWORD s_told = 0;
    if (!g_serverIsLocal) {
        ReleaseAllNpcs("two hosts: this PC follows the other one");
        g_claimedByClient.clear();
        g_takeBack.clear();
        g_cfgNpcRole = kNpc_Client;
        WriteLog("[NPC] two PCs have Role=host and the server is not on this one: this PC is a client until the game "
                 "is closed. Set Role=client under [NPC] in this PC's OblivionLAN.ini.");
        CornerMessage("OblivionLAN: two PCs have Role=host. This one now follows the other: set Role=client in its ini.", 10.0f);
    } else if (!s_told || (DWORD)(now - s_told) > 120000) {
        s_told = now ? now : 1;
        WriteLog("[NPC] another PC also has Role=host: it must be Role=client (a PC on 0.55 changes by itself).");
        CornerMessage("OblivionLAN: another PC also has Role=host. It must be set to Role=client in its OblivionLAN.ini.", 10.0f);
    }
}

static void OnObseMessage(OBSEMessagingInterface::Message* msg) {
    if (!msg) return;
    switch (msg->type) {
    case OBSEMessagingInterface::kMessage_PreLoadGame:
    case OBSEMessagingInterface::kMessage_ExitToMainMenu:
        g_inGame = false;
        break;
    case OBSEMessagingInterface::kMessage_ExitGame:
    case OBSEMessagingInterface::kMessage_ExitGame_Console:
        g_inGame = false;
        Disconnect();
        break;
    case OBSEMessagingInterface::kMessage_PostLoadGame:
        ResetQuestBaseline(); // another save: record its stages before sharing anything
        ForEachAvatar(ResetAvatarAfterLoad);
        g_cloneBaseFailed = false;
        g_leftoverScanPending = true;
        CoopReset(); // v0.48
        g_sceneWallsOpened.clear(); // v0.51
        g_sceneWallSent.clear();
        g_npcCtl.clear();       // restrained state belongs to the previous game
        g_myClaims.clear();
        g_claimHit.clear();
        g_takeBack.clear();
        g_pendingDelete.clear();
        g_killVerify.clear();
        g_deadPending.clear();     // v0.36
        EnterCriticalSection(&g_lock); g_speechOutCount = 0; g_spokenCount = 0; g_sayQueueCount = 0; LeaveCriticalSection(&g_lock);
        g_lastRebuild.clear();     // v0.33: FF references are reused by the next game
        g_pendingRebuild.clear();
        g_claimedByClient.clear();
        g_npcCopyOf.clear();
        g_npcHostOf.clear();
        g_npcSpawn.clear();
        g_npcHiddenOriginals.clear();
        g_hiddenLocalSpawns.clear(); // the save has its own enable states
        g_spareBases.clear();        // created in the previous game
        g_knownClones.clear();
        g_deadRefs.clear();
        g_killEcho.clear();
        g_watched.clear();
        g_pendingTakes.clear();
        g_dropCopies.clear();
        g_dropOrigin.clear();
        g_dropSpawns.clear();
        g_doorWants.clear();
        g_doorStates.clear();
        g_remoteForms.clear();   // made forms belong to the save
        g_remoteFormsRev.clear();
        g_announced.clear();
        g_madeLocal.clear();
        g_openContainer = 0;
        g_weatherForced = 0;
        g_aimMarker = 0;
        g_aimMarkerPending = 0;
        g_castRestrain.clear();
        g_timeGlobalsChecked = false;
        g_inGame = msg->data != nullptr; // data is the bool "load succeeded"
        g_lastLocalCell[0] = 0;
        if (g_inGame && g_socket != INVALID_SOCKET) InterlockedExchange(&g_catchUpPending, 1);
        if (g_inGame && g_cfgAutoConnect && g_socket == INVALID_SOCKET) {
            if (ConnectAndLog()) g_wantConnection = true;
        }
        break;
    }
}

// ---------------------------------------------------------------- console commands
static bool Cmd_OLANPos_Execute(COMMAND_ARGS) {
    if (result) *result = 0.0;
    TESObjectREFR* ref = thisObj ? thisObj : GetPlayerRef();
    float* p = ref ? ref->GetPos() : nullptr;
    if (!p) return true;
    char cell[16];
    GetCellKey(ref, cell);
    LogF("[POS] form=%08X x=%.3f y=%.3f z=%.3f yaw=%.1f cell=%s", ref->refID,
        (double)p[0], (double)p[1], (double)p[2], ref->rotZ * 57.29577951308232, cell);
    if (result) *result = 1.0;
    return true;
}

static bool Cmd_OLANConnect_Execute(COMMAND_ARGS) {
    g_inGame = true; // only callable from a loaded game
    bool ok = ConnectAndLog();
    g_wantConnection = true;
    if (result) *result = ok ? 1.0 : 0.0;
    return true;
}

static bool Cmd_OLANSend_Execute(COMMAND_ARGS) {
    bool ok = SendPlayerState();
    WriteLog(ok ? "[NET TX] Position sent" : "[NET ERROR] Not connected (OLANConnect first)");
    if (result) *result = ok ? 1.0 : 0.0;
    return true;
}

static bool Cmd_OLANSync_Execute(COMMAND_ARGS) {
    bool ok = SendPlayerState();
    if (result) *result = ok ? 1.0 : 0.0;
    return true;
}

static bool Cmd_OLANPeers_Execute(COMMAND_ARGS) {
    if (result) *result = 0.0;
    PeerState copy[kMaxPeers];
    unsigned packets; UInt32 myId;
    EnterCriticalSection(&g_lock);
    memcpy(copy, g_peers, sizeof(copy));
    packets = g_receivedStates; myId = g_myId;
    LeaveCriticalSection(&g_lock);
    unsigned count = 0;
    DWORD now = GetTickCount();
    for (auto& p : copy) {
        if (!p.active) continue;
        ++count;
        if (p.hasState)
            LogF("[PEERS] id=%u v%s pos=(%.1f, %.1f, %.1f) yaw=%.1f cell=%s age=%ums level=%d gold=%d bounty=%d avatar=%08X",
                p.id, p.ver[0] ? p.ver : "?", (double)p.x, (double)p.y, (double)p.z, (double)p.yaw, p.cell,
                (unsigned)(now - p.tick), p.level, p.gold, p.bounty, AvatarOfPeer(p.id) ? AvatarOfPeer(p.id)->refID : 0);
        else
            LogF("[PEERS] id=%u (no position yet)", p.id);
    }
    LogF("[PEERS] me=%u connected_peers=%u received_states=%u auto=%d udp=%s direct_move=%d",
        myId, count, packets, g_autoApply ? 1 : 0,
        InterlockedCompareExchange(&g_udpOk, 0, 0) == 2 ? "on" : "off", g_cfgDirectMove ? 1 : 0);
    if (result) *result = (double)count;
    return true;
}

static bool Cmd_OLANBind_Execute(COMMAND_ARGS) {
    if (result) *result = 0;
    if (!thisObj || thisObj->refID == 0x14 || !thisObj->IsActor()) {
        WriteLog("[AVATAR] Bind rejected: select a non-player test NPC in the console, then OLANBind");
        return true;
    }
    // The automatic avatar is replaced by the NPC picked by hand.
    if (g_avatarAuto) RemoveAutoAvatar("replaced by OLANBind");
    g_spawnBase = 0;
    // Give back the previous avatar if it was hidden.
    if (g_avatarHidden) { RunOnRef(ResolveAvatar(), "Enable"); g_avatarHidden = false; }
    if (UInt32 host = HostRefOfLocal(thisObj->refID)) g_npcCtl.erase(host); // no longer a host-driven NPC
    g_cloneBase = 0;
    g_moveToStreak = 0;
    g_boundActorRef = thisObj->refID;
    g_needMoveTo = true;
    g_appliedEquipPeer = 0;
    g_appliedEquipVersion = 0;
    g_avatarAnim[0] = 0;
    ResetAvatarActionState();
    g_lastApplyTick = 0;
    g_lastSkipReason[0] = 0;
    if (g_cfgRestrainAvatar) RunOnRef(thisObj, "SetRestrained 1");
    TESObjectREFR* resolved = ResolveAvatar();
    char cell[16];
    GetCellKey(thisObj, cell);
    LogF("[AVATAR] Bound actor %08X in %s (lookup=%s, restrained=%d). It now follows the remote player.",
        g_boundActorRef, cell, resolved == thisObj ? "ok" : "MISMATCH", g_cfgRestrainAvatar ? 1 : 0);
    if (result) *result = 1;
    return true;
}

static bool Cmd_OLANUnbind_Execute(COMMAND_ARGS) {
    if (g_avatarAuto || g_spawnBase) {
        RemoveAutoAvatar("OLANUnbind");
        g_cfgAutoAvatar = false;
        WriteLog("[AVATAR] Automatic avatar off until the game restarts (or OLANBind an NPC)");
        if (result) *result = 1;
        return true;
    }
    if (g_avatarHidden) { RunOnRef(ResolveAvatar(), "Enable"); g_avatarHidden = false; }
    int oldFlags = g_avatarFlags;
    ResetAvatarActionState(false);
    if (g_cfgRestrainAvatar) RunOnRef(ResolveAvatar(), "SetRestrained 0");
    if (oldFlags > 0 && (oldFlags & kFlag_Sneak)) RunOnRef(ResolveAvatar(), "SetForceSneak 0");
    if (oldFlags > 0 && (oldFlags & kFlag_Weapon)) RunOnRef(ResolveAvatar(), "SetAlert 0");
    g_boundActorRef = 0;
    WriteLog("[AVATAR] Unbound actor; no more position updates");
    if (result) *result = 1;
    return true;
}

static bool Cmd_OLANApply_Execute(COMMAND_ARGS) {
    bool ok = ApplyRemote(true);
    if (result) *result = ok ? 1.0 : 0.0;
    return true;
}

static bool Cmd_OLANAuto_Execute(COMMAND_ARGS) {
    g_autoApply = !g_autoApply;
    LogF("[AVATAR] Automatic follow %s", g_autoApply ? "ON" : "OFF");
    if (result) *result = g_autoApply ? 1.0 : 0.0;
    return true;
}

// Logs what the player (or the selected actor) wears, as sent over the network.
static bool Cmd_OLANEquip_Execute(COMMAND_ARGS) {
    TESObjectREFR* ref = thisObj ? thisObj : GetPlayerRef();
    UInt32 worn[kMaxEquip];
    int count = CollectWorn(ref, worn, kMaxEquip);
    if (result) *result = count;
    if (count < 0) { WriteLog("[EQUIP] Could not read inventory"); return true; }
    char line[600];
    int len = sprintf_s(line, "[EQUIP] %08X wears %d synced items:", ref->refID, count);
    for (int i = 0; i < count; ++i) len += sprintf_s(line + len, sizeof(line) - len, " %08X", worn[i]);
    WriteLog(line);
    LogF("[EQUIP] add mode=%s, avatar=%08X, last sent=%d items",
        g_addMode == kAdd_Console ? "console" : "engine", g_boundActorRef, g_lastSentEquipCount);
    return true;
}

static bool Cmd_OLANDisconnect_Execute(COMMAND_ARGS) {
    ForEachAvatar(HideAvatarConnectionLost);
    ReleaseAllNpcs("disconnected");
    ReleaseWeather();
    g_wantConnection = false;
    g_cfgAutoConnect = false; // until the game restarts
    Disconnect(); WriteLog("[NET] Disconnected (no automatic reconnection until OLANConnect)");
    if (result) *result = 1.0;
    return true;
}

// Script getters kept from v0.9 for anyone who built the optional test script.
static bool GetFreshRemote(float xyz[3]) {
    PeerState p;
    if (!GetFollowedPeer(p)) return false;
    xyz[0] = p.x; xyz[1] = p.y; xyz[2] = p.z;
    return true;
}
static bool Cmd_OLANRemoteReady_Execute(COMMAND_ARGS) {
    float xyz[3]; if (result) *result = GetFreshRemote(xyz) ? 1.0 : 0.0;
    return true;
}
static bool Cmd_OLANRemoteX_Execute(COMMAND_ARGS) {
    float xyz[3]; if (result) *result = GetFreshRemote(xyz) ? xyz[0] : 0.0;
    return true;
}
static bool Cmd_OLANRemoteY_Execute(COMMAND_ARGS) {
    float xyz[3]; if (result) *result = GetFreshRemote(xyz) ? xyz[1] : 0.0;
    return true;
}
static bool Cmd_OLANRemoteZ_Execute(COMMAND_ARGS) {
    float xyz[3]; if (result) *result = GetFreshRemote(xyz) ? xyz[2] : 0.0;
    return true;
}

// Order matters: opcodes are assigned sequentially from the base (0x2F80...).
// New commands go at the end so existing opcodes in compiled scripts stay valid.
static CommandInfo kPos = {"OLANPos", "", 0, "Log player (or selected ref) position and cell", 0, 0, nullptr, Cmd_OLANPos_Execute, nullptr, nullptr, 0};
static CommandInfo kConnect = {"OLANConnect", "", 0, "Connect to the LAN server from OblivionLAN.ini", 0, 0, nullptr, Cmd_OLANConnect_Execute, nullptr, nullptr, 0};
static CommandInfo kSend = {"OLANSend", "", 0, "Send player position once", 0, 0, nullptr, Cmd_OLANSend_Execute, nullptr, nullptr, 0};
static CommandInfo kDisconnect = {"OLANDisconnect", "", 0, "Disconnect from LAN server", 0, 0, nullptr, Cmd_OLANDisconnect_Execute, nullptr, nullptr, 0};
static CommandInfo kSync = {"OLANSync", "", 0, "Send current local state", 0, 0, nullptr, Cmd_OLANSync_Execute, nullptr, nullptr, 0};
static CommandInfo kPeers = {"OLANPeers", "", 0, "Log connected players and their positions", 0, 0, nullptr, Cmd_OLANPeers_Execute, nullptr, nullptr, 0};
static CommandInfo kBind = {"OLANBind", "", 0, "Use the selected disposable NPC as the remote player's avatar", 1, 0, nullptr, Cmd_OLANBind_Execute, nullptr, nullptr, 0};
static CommandInfo kApply = {"OLANApply", "", 0, "Move the avatar to the remote position now", 0, 0, nullptr, Cmd_OLANApply_Execute, nullptr, nullptr, 0};
static CommandInfo kUnbind = {"OLANUnbind", "", 0, "Release the avatar NPC", 0, 0, nullptr, Cmd_OLANUnbind_Execute, nullptr, nullptr, 0};
static CommandInfo kRemoteReady = {"OLANRemoteReady", "", 0, "1 if recent remote position available", 0, 0, nullptr, Cmd_OLANRemoteReady_Execute, nullptr, nullptr, 0};
static CommandInfo kRemoteX = {"OLANRemoteX", "", 0, "Latest remote X", 0, 0, nullptr, Cmd_OLANRemoteX_Execute, nullptr, nullptr, 0};
static CommandInfo kRemoteY = {"OLANRemoteY", "", 0, "Latest remote Y", 0, 0, nullptr, Cmd_OLANRemoteY_Execute, nullptr, nullptr, 0};
static CommandInfo kRemoteZ = {"OLANRemoteZ", "", 0, "Latest remote Z", 0, 0, nullptr, Cmd_OLANRemoteZ_Execute, nullptr, nullptr, 0};
static CommandInfo kAuto = {"OLANAuto", "", 0, "Toggle automatic avatar follow", 0, 0, nullptr, Cmd_OLANAuto_Execute, nullptr, nullptr, 0};
static CommandInfo kEquip = {"OLANEquip", "", 0, "Log synced equipment of player or selected actor", 0, 0, nullptr, Cmd_OLANEquip_Execute, nullptr, nullptr, 0};

extern "C" {
__declspec(dllexport) bool OBSEPlugin_Query(const OBSEInterface* obse, PluginInfo* info) {
    if (!info) return false;
    info->infoVersion = PluginInfo::kInfoVersion;
    info->name = "OblivionLAN";
    info->version = 64;
    if (!obse || obse->isEditor) return false;
    if (obse->oblivionVersion != kOblivion_1_2_416) {
        LogF("[QUERY] Refused: Oblivion version %08X is not 1.2.0.416", obse->oblivionVersion);
        return false;
    }
    WriteLog("[QUERY] OblivionLAN v" OLAN_VERSION_STR " queried by xOBSE");
    return true;
}

__declspec(dllexport) bool OBSEPlugin_Load(const OBSEInterface* obse) {
    if (!obse || !obse->RegisterCommand) return false;
    if (!g_lockReady) { InitializeCriticalSection(&g_lock); g_lockReady = true; }
    RotateLog();
    SaveCtx(g_freshCtx); // starting values of an avatar slot
    g_pluginHandle = obse->GetPluginHandle();
    LoadConfig(obse->GetOblivionDirectory ? obse->GetOblivionDirectory() : "");
    InstallEnginePatches();

    g_console = static_cast<OBSEConsoleInterface*>(obse->QueryInterface(kInterface_Console));
    if (!g_console || g_console->version < 2 || !g_console->RunScriptLine2) {
        WriteLog("[ERROR] xOBSE console interface v2 unavailable; avatar movement disabled");
        g_console = nullptr;
    }
    g_tasks = static_cast<OBSETasks2Interface*>(obse->QueryInterface(kInterface_Tasks2));
    if (!g_tasks || !g_tasks->EnqueueTask) {
        WriteLog("[ERROR] xOBSE Tasks2 interface unavailable (xOBSE 22.10+ needed); automatic sync disabled");
        g_tasks = nullptr;
    }
    g_events = static_cast<OBSEEventManagerInterface*>(obse->QueryInterface(kInterface_EventManager));
    if (!g_events) WriteLog("[ERROR] xOBSE event manager unavailable; NPC deaths will not be shared");
    g_messaging = static_cast<OBSEMessagingInterface*>(obse->QueryInterface(kInterface_Messaging));
    if (g_messaging && g_messaging->RegisterListener)
        g_messaging->RegisterListener(g_pluginHandle, "OBSE", OnObseMessage);
    auto* cmdTable = static_cast<OBSECommandTableInterface*>(obse->QueryInterface(kInterface_CommandTable));
    g_cmdTable = cmdTable;
    if (cmdTable && cmdTable->GetByName) g_isWeaponOutCmd = cmdTable->GetByName("IsWeaponOut");
    if (!g_isWeaponOutCmd || !g_isWeaponOutCmd->eval) {
        g_isWeaponOutCmd = nullptr;
        WriteLog("[ACTION] IsWeaponOut not found; weapon drawn is guessed from the draw/sheathe animations");
    }

    // Experimental fixed opcode base; do not combine with conflicting OBSE plugins.
    obse->SetOpcodeBase(0x2F80);
    CommandInfo* commands[] = {&kPos, &kConnect, &kSend, &kDisconnect, &kSync, &kPeers, &kBind,
        &kApply, &kUnbind, &kRemoteReady, &kRemoteX, &kRemoteY, &kRemoteZ, &kAuto, &kEquip};
    for (CommandInfo* c : commands) {
        if (!obse->RegisterCommand(c)) { LogF("[ERROR] RegisterCommand %s failed", c->longName); return false; }
    }
    if (g_tasks) g_tickTask = g_tasks->EnqueueTask(OnTick);
    LogF("[LOAD] OblivionLAN v" OLAN_VERSION_STR " loaded; auto sync %s, console bridge %s",
        g_tickTask ? "ON" : "OFF", g_console ? "ON" : "OFF");
    return true;
}
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) {
    // No socket teardown under the loader lock; the OS releases them at exit.
    return TRUE;
}
