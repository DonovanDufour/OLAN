# Oblivion LAN v0.10 — avatar automatique (expérimental)

Un PNJ jetable suit automatiquement la position et l'orientation de l'autre joueur. Plus besoin de .esp ni du Construction Set : la DLL lance elle-même les commandes natives `SetPos` / `SetAngle` / `MoveTo` à chaque frame (tâche xOBSE sur le thread du jeu).

Ce n'est pas encore une coop complète : pas d'animations, pas de combat, pas de synchro d'inventaire ou de quêtes. Le PNJ se téléporte environ 10 fois par seconde.

## Nouveautés v0.10

- Synchro automatique : ta position part toute seule après `OLANConnect` (10/s), plus besoin de `OLANSync`.
- Le PNJ lié suit l'autre joueur tout seul (`OLANAuto` active ou coupe ce suivi).
- Cellule réelle envoyée (`I…` intérieur, `W…` extérieur) : le PNJ ne bouge que si vous êtes au même endroit.
- Quand tu passes une porte, le PNJ est amené dans ta cellule (`MoveTo player`) puis replacé.
- IP du serveur dans `Data\OBSE\Plugins\OblivionLAN.ini` : vrai jeu en LAN entre 2 PC possible.
- Connexion avec un délai max de 2 s : le jeu ne gèle plus si le serveur est absent.
- Le journal n'enregistre plus chaque paquet (il faisait 1,2 Mo).

## Test sur un seul PC (bot d'écho)

1. Garde une copie de la v0.9 : `plugin\src\archive\OblivionLAN_v0.9.dll`.
2. Copie `plugin\src\build\OblivionLAN.dll` (déjà compilée) dans `Oblivion\Data\OBSE\Plugins\`.
   Pour recompiler toi-même : `plugin\src\COMPILER_FACILE.bat`.
3. Lance `server\START_SERVER.bat`, puis `client\START_ECHO_BOT.bat`.
4. Lance Oblivion avec `obse_loader.exe` et charge une sauvegarde de test.
5. Console (`²`) : `OLANConnect`
6. Clique un PNJ jetable (pas un PNJ de quête), puis tape `OLANBind`. Ferme la console.
7. Marche : le PNJ doit te suivre à 150 unités sur le côté et tourner comme toi.
8. `OLANPeers` écrit l'état dans `OblivionLAN_plugin.log`. `OLANUnbind` libère le PNJ.

Ne sauvegarde pas après un test : le PNJ reste déplacé et immobilisé (`SetRestrained`).

## Test LAN avec 2 PC

1. PC hôte : `server\START_SERVER.bat`. Autorise Python dans le pare-feu Windows (réseau privé, port TCP 28777).
2. Sur chaque PC, édite `Oblivion\Data\OBSE\Plugins\OblivionLAN.ini` (créé au premier lancement) :
   `Server=` IP locale de l'hôte (ex. `192.168.1.20`, voir `ipconfig`), et un `Name=` différent pour chacun.
3. Chaque joueur fait `OLANConnect`, puis `OLANBind` sur un PNJ jetable proche de lui.
4. Le PNJ de chaque PC représente l'autre joueur.

## Fichier OblivionLAN.ini

```ini
[Network]
; IP du PC qui lance le serveur
Server=127.0.0.1
Port=28777
; lettres, chiffres, _ et - (24 max)
Name=OblivionGOG
; 1 = connexion auto au chargement d'une sauvegarde
AutoConnect=0
[Sync]
; envois de position et déplacements du PNJ par seconde (1-30)
SendHz=10
ApplyHz=10
; le PNJ ne bouge pas si l'autre joueur est plus loin (unités du jeu)
MaxDistance=4000
; 1 = immobilise le PNJ (SetRestrained) pour que son IA ne le déplace pas
RestrainAvatar=1
```

Pas de commentaire en fin de ligne (`Server=1.2.3.4 ; ...`) : Windows le lirait comme faisant partie de la valeur.

## En cas de problème

Envoie les lignes `[CONFIG]`, `[LOAD]`, `[NET…]` et `[AVATAR]` de `OblivionLAN_plugin.log` (dossier d'Oblivion).
`[AVATAR] waiting: …` indique pourquoi le PNJ ne bouge pas (pas de position reçue, autre cellule, trop loin).
Retour arrière : remets `plugin\src\archive\OblivionLAN_v0.9.dll` dans `Data\OBSE\Plugins`.

## v0.45 — la réplique elle-même voyage : sous-titre et voix chez l'autre joueur

- La 0.44 restait muette : faire redire le sujet par le même PNJ (`SayTo`) dépend des conditions des INFO, rarement vraies pour un autre auditeur. Le sujet n'est plus rejoué. Le détour est maintenant sur `Actor::Speak` (0x5F7310, prologue `push -1 ; push 0x9C29C9`, 7 octets, `ret 0x24`, durée en ST0 ; args : chemin de la voix, sound**, type et valeur d'émotion, longueur du texte, 4 drapeaux), par où passe toute réplique vocale.
- Le détour ne fait que noter l'appel (acteur, chemin, émotion). À la frame suivante (`ResolveSpokenLines`), le texte est lu dans l'item de dialogue du process (`+0x250`, nœud courant en `item+8`, réponse : texte `+0`, voix `+0x10`) si sa voix est la même ; le moteur n'écrit l'item qu'après le retour de Speak (0x62A2AE). Le menu de dialogue passe par une autre voie (0x6018EF, son 2D, pas d'item) : son texte est lu dans le menu (`DialogMenu` : tile du texte `+0x2C`, interlocuteur `+0x60`, trouvé par `g_TileMenuArray` 0xB13970). Le texte du menu est aussi surveillé à chaque frame (`PollDialogueText`) : un texte stable 350 ms que le détour n'a pas envoyé part seul.
- Seules partent les répliques dites à notre joueur (cible du process `+0x258`) ou dans notre menu de dialogue. Message `say` : ref du PNJ, nom, texte et chemin de la voix en hexadécimal, émotion, `conv` (1 = menu de dialogue). Le serveur valide les longueurs (48, 404, 200 octets).
- Réception : sous-titre « Nom : texte » dans un tile à nous (`Data\Menus\OblivionLAN\subtitle.xml`, centré, `[Dialogue] SubtitleY` % de la hauteur, 3 à 12 s selon la longueur ; repli sur les messages du coin si le XML manque). La voix est jouée par `Actor::Speak` sur le même PNJ s'il est chargé chez nous (slot 0 du process `+0x220`, après `StopSound` vt+0x344 ; le son est libéré à la fin par nos soins si aucun dialogue n'a commencé). Pas de voix si nous parlons nous-mêmes à ce PNJ. Une exception coupe la voix pour la session.
- Ini : `[Dialogue] Subtitles` (0 aucun, 1 conversations et PNJ chargés ici, 2 tout), `Voice` (0/1), `SubtitleY` (5 à 95, défaut 66).
- Non vérifié en jeu au moment d'écrire ces lignes.

## v0.44 — répliques audibles, faux « dits » à l'ouverture du menu

- Journal hôte 20:10 : les `SayTo <avatar> <sujet> 1` s'exécutaient (GREETING 000000C8, sujets 000025A5…) mais rien n'était audible : les INFO de dialogue ont des conditions écrites pour le joueur comme interlocuteur ; avec l'avatar comme cible le sélecteur ne trouve aucune réplique valide. Rejoué désormais avec `SayTo player <sujet> 1 1` (bForceSubtitles, bNoTargetLook : le PNJ ne se tourne pas vers nous), sous un drapeau `g_replayingSpeech` que le détour ignore (sinon renvoi en boucle).
- À l'ouverture du menu, le jeu passe tous les sujets listés au sélecteur pour savoir lesquels afficher (0x6B8EB8 → 0x530020 → 0x52F010) : 8 « said topic » en une seconde dans le journal. Le détour lit maintenant l'adresse de retour et ignore 0x530040 (cette vérification) et 0x52F0F3 (récursion du sélecteur) ; seules les voies 0x52F790 (Say/SayTo) et 0x52F770 (gestionnaire de conversation) comptent.

## v0.43 — répliques : le menu de dialogue est enfin couvert

- Journaux de la session du 9/11 : seuls les sujets HELLO (000000D2, l'interpellation de loin) et GOODBYE (000000D4) passaient ; pendant le dialogue du joueur 4 (`[ICON] … is talking to an NPC`), rien. Le menu de dialogue n'appelle pas `TESTopic::CreateDialogueItem` (0x52F790) pour la salutation et les sujets : il passe par le gestionnaire de conversation (0x6B9128 / 0x6B9419 → enveloppe 0x52F770 → `TESTopic::PickInfo` 0x52F010, puis 0x52F570 pour assembler les réponses). Le détour est déplacé sur 0x52F010 (prologue `sub esp,0x14 ; mov eax,[esp+0x18]`, 7 octets ; args : out*, speaker, listener, flag, 0, 0), commun à tous les chemins (Say/SayTo via 0x52F790, menu via 0x52F770, 0x530020). Le sélecteur pouvant tourner plusieurs fois pour une même réplique, un envoi au plus par (orateur, sujet) toutes les 700 ms.
- Au passage : le canevas HUD lu sur `menuRoot` vaut 1707×960 en 16:9 (hauteur fixe 960), et l'écusson s'est bien affiché chez les deux joueurs (`[HUD] badge … of the screen`).

## v0.42 — un client prend enfin les coups des PNJ de l'hôte

- Signalé sur ModDB : « the client user cannot ever take damage from enemies ». Chemin prévu : le PNJ de l'hôte frappe l'avatar du client chez l'hôte → `OnHealthDamage` → message `hit` → le client perd la vie. Or aucun journal n'a jamais contenu « [COMBAT] avatar of player … hit » : l'événement xOBSE `OnHealthDamage` ne se déclenche pas pour ces coups (déjà vu pour les coups du joueur sur les pantins, contourné en 0.22 par la détection de perte de vie). Même contournement ici : dans le bloc stats de `RunAvatar` (toutes les 300 ms, hôte seulement), la vie lue de l'avatar est comparée à la valeur où nous l'avions laissée (`g_avatarHealthSeen`, posée après notre `ModStat`) ; une baisse qui n'est pas la nôtre est un coup local → `hit` au joueur. Les coups reçus par le joueur lui-même baissent `peer.stats` → `ModStat` → `g_avatarHealthSeen` suit : pas de double comptage. Côté client, les copies de PNJ sont retenues et ne frappent pas.

## v0.41 — nom du joueur sur l'avatar, arc en main après l'épée

- **Nom** : le jeu affiche le nom de la base PNJ quand on regarde l'avatar (« MMale »). Notre copie de base (`g_avatarCloneBase`) est renommée avec le nom du joueur (`SetName "nom"` xOBSE sur la référence, champ `g_avatarNameSet` par emplacement ; caractères limités à alphanumériques, espace, `-`, `_`, `.`).
- **Arc jamais pris en main** (journal : « never shows 00025231 (type 33) as worn after 3 tries ») : `Actor::EquipItem` n'a aucun effet sur une arme tant que l'acteur a l'arme sortie (+0x115 = 1). L'état est remis à rengainé avant d'équiper (la vérification toutes les 2 s la redégaine ensuite), et à partir du 2e essai la commande console `EquipItem <id> 0 1` est utilisée ; 4 essais au lieu de 3.
- **Bot d'écho** : renvoie aussi `look` et `sheet` du joueur.

## v0.40 — écusson HUD au-dessus des autres joueurs

- Un arbre de tuiles lu depuis `Data\Menus\OblivionLAN\marker.xml` (`Tile::ReadXML` 0x590420 sur `menuRoot`, `InterfaceManager` 0x582160(0,1) +0x68) : un `<rect>` par avatar avec une `<image>` (icône d'inventaire de bouclier de garde, `Menus\Icons\Armor\TownGuardAn\shield.dds`) et un `<text>` (nom du joueur, reçu dans `welcome`/`join`, champ `name` de `PeerState`). À chaque image, la tête de l'avatar (+135) est projetée à l'écran avec la caméra du monde (`SceneGraph` 0xB333CC +0xDC ; rotation monde +0x64, position +0x88, frustum +0xEC, viewport +0x110). Les axes de la caméra sont choisis parmi les colonnes de la rotation en les comparant au cap du joueur et au haut du monde (pas d'hypothèse sur la convention Gamebryo) ; `x`/`y` posés par `UpdateFloat` 0x58CEB0, `visible` 2/1, texte par `UpdateString` 0x58CED0. Masqué en mode menu, hors jeu, déconnecté, avatar caché ou derrière la caméra. Taille du canevas lue sur `menuRoot` (sinon 1024×768) — à vérifier en jeu (`[HUD]` dans le journal, Verbose=1 pour la position).
- `[Marker] HUD=1` (0 : pierre 3D `[Icons] Player` comme avant), `Name=1`. Si le xml manque, retour automatique à la pierre 3D.

## v0.39 — marqueur réduit

- `[Icons] PlayerScale` passe de 200 à 50 par défaut : la pierre de Welkynd fantomatique est grande, à 200 % elle masquait la tête de l'avatar.

## v0.38 — marqueur permanent au-dessus des autres joueurs

- Le système d'icônes de la 0.25 gagne un troisième type (3, « marqueur joueur ») affiché dès qu'aucune icône dialogue/troc n'est due : statique `[Icons] Player` (défaut `SE32WelkyndStone` 00012D15, pierre de Welkynd fantomatique lumineuse, `Clutter\SE32WelkydStoneGhostly.NIF`), échelle `PlayerScale` (200 %), 145 unités au-dessus de la tête, rotation lente. `Player=0` le désactive ; `0004CB07` (`FXLightBeamLong01`) donne un faisceau de lumière repérable de loin en donjon. Les marqueurs restants sont ramassés par le balayage des avatars oubliés comme les autres icônes.
- Les marqueurs de carte (boussole) ont été écartés : une référence `MapMarker` créée par `PlaceAtMe` n'a pas l'`ExtraMapMarker` que la boussole exige, et le moteur ne fournit pas de constructeur accessible.

## v0.37 — difficulté de l'hôte appliquée à tous

- Le curseur de difficulté est `PlayerCharacter::gameDifficultyLevel` (+0x734, flottant −1..1, SDK xOBSE). L'hôte (`[NPC] Role=host`) l'envoie en message `diff` quand il change et toutes les 10 s ; les clients l'écrivent dans leur joueur (`[DIFF]` dans le journal). `[Game] SyncDifficulty=1` (0 : chacun garde le sien). Le relais limite à 2/s et refuse une valeur hors −1..1.

## v0.36 — répliques des PNJ partagées, morts mémorisées à distance

- **Répliques** : tout ce qu'un acteur dit passe par `TESTopic::CreateDialogueItem` (0x52F790, thiscall : this = topic, speaker, listener, 0, 0) : menu de dialogue (salutation, sujets), commandes `Say`/`SayTo` (handlers 0x5118D0 / 0x511AB0 → `HighProcess::SayTopic` vtable +0x1A4 = 0x62A9C0, qui range l'item dans le process +0x250), conversations IA. Détour sur le prologue `push -1 ; push 0x9CA5AB` (7 octets) : si l'auditeur est notre joueur, (speaker, topic) part en message `say` (5/s côté relais). Les autres PC font dire le sujet par le même PNJ (copie locale via `LocalOfHost`) à l'avatar du joueur : `SayTo <avatar> <topic> 1` (ou `Say` si l'avatar n'est pas là). La réplique exacte est rechoisie par les conditions (étapes de quête partagées) : en général la même, parfois une autre du même sujet. `[Dialogue] Share=1`.
- **Morts mémorisées** : une mort reçue pour un acteur non chargé ici (joueurs éloignés) est gardée dans `g_deadPending` et appliquée toutes les 2 s dès que l'acteur est chargé (`RetryPendingDeaths`). Avant, elle était perdue (« Unknown actor … not loaded here »).
- **Limite moteur** : chaque PC ne simule que les cellules autour de son propre joueur. Les PNJ loin de l'hôte restent pilotés localement, les avatars ne sont visibles que dans les cellules chargées ; les portes, coffres, objets, quêtes, heure, météo et maintenant les morts sont partagés par identifiant quelle que soit la distance.

## v0.35 — avatar laissé tranquille après Enable/MoveTo, scènes scriptées non partagées

- **Plantage hôte sur un thread secondaire (0x6A8969, acteur nul)** à l'instant « visible again » : `Enable` fait charger le 3D de l'avatar par le thread de chargement du moteur, et la même image envoyait `PlayGroup`, l'animation de rengainage et `SetPos`. Désormais `RunAvatar` ne touche à rien (ni déplacement, ni animation, ni arme, ni siège, ni cheval, ni icône, ni tenue) tant que `AvatarSettled` est faux : `niNode` présent et 1 s depuis le dernier `Enable`/`MoveTo` (1,5 s en 0.34, pour la tenue seulement).
- **Murs de la salle d'attente de la Porte étrange (SE01Door) restés en place chez l'hôte** : le client a parlé à Haskill, ses étapes 20→201 sont arrivées par `SetStage` pendant que l'hôte était ailleurs ; l'animation de l'activateur `SE01WaitingRoomWallsAct` (réf `SE01WaitingRoomREF` 0005C3B2) jouée par le script d'étape n'a donc jamais eu lieu chez lui. Les quêtes « scène » pilotées par le dialogue local ne sont plus partagées : liste intégrée `kSceneQuests` (Charactergen 0002466E, MQ01 0001E723, SE01Door 000133BF), `[Quests] ExcludeScenes=1` (0 pour revenir au partage). Dépannage d'une partie déjà touchée : console, `prid 5C3B2` puis `disable`.

## v0.34 — plantage à l'arrivée de l'avatar, objet joueur surveillé

- **Plantage client à 0x47B87F (chargement 3D en file, nœud nul)** juste après `MoveTo player` : la même image appliquait 10 `EquipItem`/`UnequipItem` à un avatar sans 3D. L'avatar doit être « posé » (`AvatarSettled` : `niNode` présent, 1,5 s depuis le dernier `MoveTo`/`Enable`, champ `g_avatarShowTick`) avant la tenue, le visage et la reconstruction d'arme. `SafeUpdate3D` reporte aussi toute reconstruction d'un acteur sans `niNode`.
- **Plantage client dans le moteur (0x40D187, `call edx`)** : le pointeur de vtable du joueur (0xB333C4 → objet) valait 0x00A73A11 au lieu de 0x00A73A0C (un octet changé). Cause inconnue. `CheckPlayerObject` compare ce pointeur avant le travail du plugin, après l'étape d'envoi et après tout le travail : il le répare et écrit `[CRASH?] ... last step` pour désigner l'étape coupable si c'est le plugin.
- **Journal de plantage** : les adresses de retour dans la DLL sont listées (`OLAN+offset`, elles étaient filtrées), plus les 8 premiers mots de la pile et la vtable du joueur.

## v0.33 — relais : un joueur figé ne bloque plus les autres

- Le serveur attendait (`drain()`) que chaque joueur ait lu avant de passer au suivant : un jeu qui ne lisait plus (fenêtre non active en mode deux instances, plantage en cours) retenait les messages de tout le monde. Les lignes sont maintenant mises en file sans attendre ; au-delà de 512 Kio en attente pour un joueur, il est déconnecté (`not reading ... dropped` dans la console) et les autres continuent. Chaque message n'est sérialisé qu'une fois par diffusion.
- Plugin : les horodatages de reconstruction 3D (`g_lastRebuild`, `g_pendingRebuild`) sont vidés au chargement d'une sauvegarde (les références FF sont réutilisées) ; la vérification de la fenêtre au premier plan (curseur) se fait 10 fois par seconde au lieu d'à chaque image.
- Tests : 39 (deux nouveaux sur la file d'envoi).

## v0.32 — souris rendue quand la fenêtre du jeu n'a pas le focus

- En fenêtré, le jeu garde le curseur confiné et caché même quand une autre fenêtre est active. À chaque image, si la fenêtre au premier plan n'appartient pas à notre processus : `ClipCursor(NULL)` et `ShowCursor(TRUE)` jusqu'à visibilité (compteur mémorisé) ; quand le jeu redevient actif, autant de `ShowCursor(FALSE)` pour lui rendre son état.

## v0.31 — deux Oblivion sur un même PC (tests)

- `WinMain` (0x40E386) cherche une fenêtre de la classe du jeu (`FindWindowA`, IAT 0xA2829C) et, s'il en trouve une, la met au premier plan et quitte (`SetForegroundWindow` puis saut vers la sortie). Option `[Game] AllowSecondInstance=1` : le `je` de 0x40E3A3 devient `jmp` au chargement du plugin (avant `WinMain`), une seconde copie peut démarrer. Nécessite le mode fenêtré (`bFull Screen=0` dans Documents\My Games\Oblivion\Oblivion.ini, partagé par les deux copies) et un second dossier de jeu (ici D:\Oblivion en client vers 127.0.0.1). La fenêtre sans focus met son chronomètre en pause (0x406169). Désactivé par défaut dans le kit.

## v0.30 — assise : la vraie fonction

- Les trois méthodes de la 0.29 laissaient l'état à 0 (« state 0 after 3 s »). Vérification dans la table virtuelle du HighProcess (0xA71814) : +0x378 → 0x629630 = `return this->furniture` (un simple accesseur), alors que la vraie `SetSleepState(actor, state, furniture, marker)` est à **+0x370 → 0x654D00** (vérifie acteur ≠ joueur et données d'animation, cache des parties du corps pour les états 3-5, écrit +0x11D/+0x120/+0x124). La liste de xOBSE GameProcess.h est décalée de deux cases par rapport à cet exécutable. La machine d'états par image est le virtuel +0x400 (0x656C90). Les trois méthodes (retenu, libéré, activation du meuble) restent en alternance avec journal.

## v0.29 — épée dégainée invisible, assise : trois méthodes

- **Épée invisible** (journal : « 3D rebuild skipped (one was done 1312 ms ago) » juste après « weapon in hand ») : la limite de la 0.28 jetait la reconstruction qui place l'arme dans la main. Elle est maintenant reportée (`g_pendingRebuild`, exécutée dans `OnTick` dès que les 1,5 s sont passées), jamais perdue.
- **Assise** : ni `SetSleepState` (avatar libéré) ni l'activation du meuble n'ont assis l'avatar en 3 s (« state 0 after 3 s »). Trois méthodes à tour de rôle, journalisées : `SetSleepState` sans libérer l'avatar, `SetSleepState` libéré, `Activate <avatar> 1` sur le meuble. Le prochain journal dira laquelle marche, s'il en est une.

## v0.28 — onglets = menu 1, rafale d'Update3D, assise laissée au moteur

- **Menus toujours en pause** (journal PC 1) : les états reçus de l'autre joueur montrent `"mnu":1` quand il est dans l'inventaire : pour les quatre onglets (inventaire, stats, magie, carte) `GetTopMenuID` (0x578FE0) renvoie **1**, pas 1002-1023. `WorldMenuMode` ne reconnaissait donc jamais ces menus. L'id 1 est accepté. Deux appels de plus redirigés : le lecteur de dt (0x405290, renvoie 0 en menu quand on lui demande le dt du monde ; site 0x405297) et le dt du ciel (0x407A7B) : 19 au total.
- **Plantage** (0x47B87F, chargement 3D en file avec nœud nul, depuis `Main::Update` → 0x433590) : juste après « weapon in hand (3D rebuilt) » répété toutes les 2 s (la reconstruction « arc en main » de la 0.26 se déclenchait à chaque re-vérification d'équipement, pas seulement à un nouvel équipement) plus la reconstruction de fin de parade. `SafeUpdate3D` : au plus une reconstruction par acteur toutes les 1,5 s ; la reconstruction d'arme seulement quand une nouvelle liste d'équipement a changé quelque chose.
- **Assise** : « engine ok » toutes les 3 s mais état jamais ≥ 3 : entre deux essais l'avatar était replacé (`SetPos`) et animé à chaque image, ce qui annule l'assise. Pendant 3 s après la demande, plus de déplacement ni d'animation ; essais alternés : `SetSleepState` puis `Activate <avatar> 1` sur le meuble ; l'état constaté est journalisé (`[SIT] … state N after 3 s`).

## v0.27 — menus en temps réel : le monde bouge vraiment

- En 0.21 seuls les 8 appels à `IsMenuMode` de `Main::Update` étaient redirigés ; le monde restait figé parce que le code appelé revérifie le mode menu : `Actor::Update` (0x603500, saute toute la mise à jour à 0x6044C6), la mise à jour d'animation des références (0x474530 : seul le joueur est animé en menu ; 0x475D80, 0x476080), un utilitaire acteur (0x5E7230) et le ciel (0x540600). Ces 9 appels sont redirigés aussi (17 au total, ligne `[PATCH] … 17/17`). Le compteur de pause du chronomètre global (0xB33E90, `Pause` 0x47D120 / `Unpause` 0x47D0F0) n'est pas touché par les menus : dt reste non nul. La saisie, le code des menus, les scripts (`MenuMode`) et la mise à jour du joueur gardent la vraie réponse.

## v0.26 — assise corrigée, arme en main après changement, icône de troc réduite

- **Assise invisible** : `BaseProcess::SetSleepState` est le 222e virtuel (+0x378) et non +0x32C (décompte parti de la mauvaise ligne de l'en-tête xOBSE) : la 0.23 appelait `GetUnk0F8` (sans effet). Corrigé ; l'avatar doit maintenant s'asseoir / se coucher avec le joueur (`[SIT]`).
- **Arc pas en main** : en changeant d'arme l'arme sortie (épée → arc), l'équipement était bien changé mais la main gardait le mesh de l'ancienne arme jusqu'à un rangement/dégainage. Après tout changement d'équipement l'arme sortie, le 3D est reconstruit 300 ms plus tard avec l'état « arme sortie » conservé (`Update3D`, sans animation).
- **Icône de troc** trop grosse : taille séparée `[Icons] TradeScale=20` (le tas de pièces), `Scale=50` pour la boule de cristal.
- **Caméra bloquée en 3e personne** (parfois) : cause non identifiée ; pistes : les menus en temps réel (tester `[Game] RealTimeMenus=0`) ou l'assise. Journaux attendus.

## v0.25 — icône au-dessus de l'avatar (dialogue, troc)

- L'état du joueur porte l'identifiant du menu ouvert (`mnu`, menu du dessus via 0x578FE0). Chez les autres, un objet statique vanilla est posé (`PlaceAtMe`), réduit (`SetScale`) et maintenu 145 unités au-dessus de la tête de l'avatar, en tournant : boule de cristal (`GiantCrystalBall` 0006E625) pour dialogue/persuasion, tas de pièces (`Se03TreasurePile` 0004152B, `Clutter\CoinBundle.NIF`, présent dans Oblivion - Meshes.bsa) pour troc, entraînement, recharge, réparation et fouille d'un conteneur. `[Icons] Talk`, `Trade` (formes hex), `Scale` (%). Retiré quand le menu se ferme, quand l'avatar est caché/remplacé, et au chargement (balayage des restes). Lignes `[ICON]`.
- Kit Nexus mis à jour dans `release\OblivionLAN_v0.25.zip`.

## v0.24 — déconnexions à chaque potion, plantage au coucher, mort des monstres

- **Déconnexions répétées** (journal J2 : 9 coupures en 90 s, chacune juste après « your potion … described to the others ») : le relais ajoutait `id` = joueur au message `made`, qui portait déjà `id` = identifiant de l'objet ; `dict(type=…, id=pid, **out)` levait `TypeError`, l'exception n'était pas rattrapée et la connexion du joueur se fermait. L'objet voyage désormais sous `fid` (plugin et serveur), et une exception dans le traitement d'un message est journalisée sans couper le joueur. Chaque coupure recréait aussi l'avatar (copies `MarkForDelete` accumulées). C'était probablement la « synchro qui saute des fois ». **Relancer le serveur** pour en profiter.
- **Plantage en allant se coucher** (`Oblivion.exe` : saut à une adresse invalide depuis la mise à jour des sous-titres, acteur dont le processus était libéré) : un acteur n'est plus désactivé/supprimé tant qu'il parle (`IsTalking`) ou qu'un menu le tient ; les copies à supprimer attendent (`g_pendingDelete`) ; le menu dormir/attendre compte parmi les menus bloquants. Le plantage en quittant le jeu (`0x73A5E0`, objet global déjà détruit) est le classique « crash on exit » d'Oblivion, sans rapport avec le plugin.
- **Monstre mort chez J2, un filet de vie chez J1** : `Kill` reçu de l'autre PC est vérifié 1 s plus tard (`GetDead`) ; sinon `ModAV Health -100000` puis `Kill` de nouveau.
- L'assise (v0.23) n'a pas encore été testée : les deux PC tournaient en 0.22 dans ce journal.
- Versions : plugin, serveur et bot en 0.24. Tests : 37.

## v0.23 — avatar assis, PNJ ressuscités (arène)

- **S'asseoir / se coucher** : l'état envoyé contient le meuble utilisé (`fur` référence, `fm` marqueur, `ss` état 3/4 assis, 8/9 couché), lus dans le HighProcess du joueur (+0x11D, +0x120, +0x124, cf. xOBSE GameProcess.h). L'avatar est assis par le moteur lui-même : `BaseProcess::SetSleepState` (virtuel +0x32C) avec l'état 3 (8 pour un lit) sur le même meuble et le même marqueur, libéré 2,5 s pour que l'animation d'assise joue ; état 5 (10) pour se relever quand le joueur se lève. Assis : plus de `SetPos` ni d'animation de marche/d'action. Lignes `[SIT]`.
- **Arène / PNJ ramenés à la vie** : un acteur connu mort (`g_deadRefs`) n'était plus jamais traité ; si un script le ressuscite ou réutilise sa référence (adversaires d'arène), il restait invisible/mort chez le client, et depuis la v0.22 l'hôte l'aurait même signalé mort. L'hôte vérifie `GetDead` et retire de sa liste un acteur revenu à la vie ; le client qui reçoit vivant un acteur qu'il croyait mort le ressuscite (`Resurrect 1`) ou le recopie. À confirmer avec les journaux de l'arène (le cas exact de l'adversaire invisible n'est pas certain).
- Versions : plugin, serveur et bot en 0.23. Tests : 37.

## v0.22 — coups du client comptés, PNJ qui attaque son dernier agresseur, morts partagés

- **Dégâts du joueur 2** (journal : 225 attaques, aucune ligne `[COMBAT]`) : l'événement xOBSE `OnHealthDamage` ne se déclenche jamais pour les coups portés aux PNJ pilotés, donc rien n'était envoyé et l'hôte réécrivait la vie du PNJ toutes les 300 ms. Nouveau signal : la vie d'un PNJ piloté qui baisse pendant qu'on attaque (animation `Attack*` < 1,5 s, PNJ à moins de 600 unités) = notre coup. Si c'est l'acteur lui-même (même référence) : on le prend en main (client : réclamation `npcclaim` ; hôte : il le **reprend** à la réclamation du client, bit `0x200` dans l'instantané, le client lâche sa réclamation) → il est libéré (`SetRestrained 0`), son IA se retourne contre celui qui l'a frappé et nos coups comptent. Si c'est une copie d'un acteur de l'autre PC : `npcdmg` avec la perte constatée, et là-bas le PNJ attaque l'avatar du frappeur (`StartCombat`, toutes les 2 s au lieu de 10). La réclamation tient 3 s après le dernier coup, puis selon les règles existantes (combat avec le joueur, dialogue, garde).
- **PNJ morts chez l'hôte, vivants chez le client** (« bandits morts vivants », possibilité de leur parler) : l'hôte n'envoyait jamais l'état mort, seulement un `npcdead` au moment du décès ; un joueur absent à ce moment (ou revenant après que ses propres créatures cachées aient été réactivées) gardait des PNJ vivants. L'instantané de l'hôte inclut maintenant les acteurs morts (bit `0x400`, 16 cadavres max) ; le client tue le même acteur, sa copie, l'original caché et ses propres créatures `FF` de même base à moins de 250 unités du cadavre (`Kill`, sans renvoi).
- Versions : plugin, serveur et bot en 0.22.

## v0.21 — menus sans pause, plus de dialogue avec les avatars

- **Menus en temps réel** : l'inventaire, les stats, la magie, la carte et les livres ne figent plus le monde (les autres joueurs et les PNJ continuent, l'heure avance). Patch du moteur (désassemblage de `Main::Update` 0x40D800) : les 8 appels à `IsMenuMode` (0x578F60) qui gardent le monde (pause du son, heure du jour, mise à jour TES, acteurs, animations, eau, ciel, graphe de scène) sont redirigés vers `WorldMenuMode`, qui répond « pas de menu » quand le menu du dessus (0x578FE0) est l'un de ceux-là. La saisie clavier/souris, le code des menus et la mise à jour du joueur lui-même gardent la vraie réponse (le joueur reste immobile dans son menu, les touches pilotent le menu). Dialogues, conteneurs, messages, options, repos continuent de mettre en pause. Option `[Game] RealTimeMenus=1` (0 pour revenir à l'ancien comportement).
- **Plus de dialogue avec les avatars** (journal du joueur 2) : le jeu plantait (`Oblivion.exe+0x19F64C`, lecture à 0) juste après « hidden: the other player is in another cell » : le joueur parlait à l'avatar (DialogMenu, qui garde un pointeur sur le PNJ) quand l'autre a changé de zone et que l'avatar a été désactivé. Détour sur `TESObjectREFR::Activate` (0x4DD260, 6 premiers octets ; xOBSE accroche à 0x4DD286) : un avatar ignore toute activation (pas de dialogue, pas de vol à la tire). En plus, l'avatar n'est jamais caché, et les PNJ locaux jamais désactivés, tant qu'un menu tenant un PNJ (dialogue, conteneur, entraînement, persuasion…) est ouvert.
- Versions : plugin, serveur et bot en 0.21 (les deux PC doivent avoir la même DLL). Tests : 36.

## v0.20 — monde, objets, 4 joueurs, flèches, UDP (à tester à 2 PC)

- **Heure, date, météo** : celui qui est en avance (dormi, attendu, voyage rapide) avance l'heure de tous ; la météo vient de l'hôte (`ForceWeather`). `[World] Sync=1`.
- **Portes et serrures** (ouvertes/fermées, crochetées), **coffres et cadavres** (contenu envoyé à la fermeture du menu), **objets ramassés** (disparaissent chez les autres) et **posés** (copie au même endroit). `[Objects] Sync=1`.
- **PNJ** : jusqu'à 96 (`[NPC] Max=64` par défaut), aussi autour des autres joueurs (pas seulement de l'hôte), et les PNJ créés par script ou les créatures tirées au sort différemment sont copiés chez le client.
- **Jusqu'à 4 joueurs** : un avatar par joueur, chacun avec sa propre copie du PNJ de base (plus de visage partagé).
- **Joueurs** : flèches tirées (vraie flèche du moteur), nage, mort (avatar inconscient), niveau/attributs/compétences/taille sur l'avatar ; or et prime visibles avec `OLANPeers`.
- **Quêtes** : à la connexion d'un joueur, chacun envoie l'étape de toutes ses quêtes commencées ; seules les étapes plus avancées sont appliquées (10 par image). `[Quests] CatchUp=1`.
- **Fluidité** : déplacements par appels directs au moteur au lieu de 4 commandes console par acteur (`[Sync] DirectMove=1`, retour automatique à la console en cas d'erreur) ; animations tirées des touches de déplacement (plus de délai) ; anticipation de 250 ms si un paquet est en retard ; positions par **UDP** quand le serveur répond en UDP (`[Network] Udp=1`), sinon TCP comme avant.
- **Réseau** : reconnexion automatique (sauf après `OLANDisconnect`), vérification de version (message en jeu si les DLL diffèrent).
- **Journal** : heure sur chaque ligne, détails seulement avec `[Log] Verbose=1`, journal renommé en `.old` au-delà de 5 Mo.
- Non synchronisés : dialogues, disposition, crimes (chacun garde sa prime), variables de quête, sorts connus et inventaire complet (l'avatar n'en a pas besoin).
- Serveur : `py -3 -m server.server` (TCP + UDP sur 28777, `--no-udp` pour TCP seul). Tests : `tests\test_protocol.py` + `tests\test_v020.py` (33 tests).
- Après le 1er test à 2 PC (journaux) : l'arc restait rengainé parce que les flèches n'étaient jamais vues comme portées et étaient ré-équipées toutes les 2 s (chaque équipement rengaine) : l'arme et les flèches tenues par le moteur comptent maintenant comme portées, et l'arme est redégainée après tout changement d'équipement. PNJ : ceux en limite de portée sortaient/rentraient de la liste (IA rendue 3 s puis replacés = « un mètre puis retour ») : marge de 30 % une fois partagés, 6 s de grâce, et les PNJ immobiles chez l'hôte ont leurs touches de déplacement effacées à chaque image. Boule de feu : l'avatar vise un marqueur invisible (XMarker) placé à 1500 unités dans la direction du tireur (`Cast`), au lieu d'un lancer sans cible qui ne montrait rien. Scripts de quête : toutes les portes chargées sont surveillées (1 s), les pièges/leviers/mécanismes déclenchés par quoi que ce soit sont rejoués chez les autres (`Activate player 1`, sans écho), et un PNJ activé par script chez l'hôte est activé chez les autres.
- Après le 2e test : l'arc ne « tire » plus quand l'autre vise (l'animation de tir et la flèche partent au lâcher réel, flèche 350 ms après) ; le dégainage en boucle venait du redégainage après chaque changement d'équipement (un objet jamais vu comme porté était ré-équipé toutes les 2 s) : un objet est abandonné après 3 essais, et l'arme est redégainée/rangée seulement si l'état réel du moteur diffère (toutes les 2 s) ; la **prime** est partagée entre les joueurs (`SetCrimeGold` au changement), donc les gardes viennent chez les deux ; dégâts aux PNJ : repli sur `ModAV` si `ModAV2` ne change rien, et la vie du PNJ frappé n'est pas réécrite pendant 0,6 s ; lignes `[COMBAT]` toujours écrites et `Verbose=1` activé sur les 2 PC pour diagnostiquer.
- Après le 3e test : **cheval** : le vrai cheval monté était aussi partagé comme PNJ (d'où le second cheval en parallèle) : les chevaux montés et ceux des avatars ne sont plus ni partagés ni pilotés ; l'état envoie la référence du cheval (`hr`) et, si le même cheval existe chez l'autre, c'est lui qui est amené à l'avatar (`MoveTo`) au lieu d'une copie, puis relâché à la descente ; pendant la montée (6 s, 2 essais) le cheval n'est plus déplacé ni retenu. **Portes** : un changement reçu pour une porte non chargée ici est mémorisé et appliqué quand on arrive devant. Les mécanismes qui se déclenchent sans arrêt (zones de déclenchement) ne sont plus partagés au-delà de 3 fois par minute.
- **Objets fabriqués par les joueurs** (potions, sorts, objets enchantés, identifiants `FF`) : à la création (événements xOBSE `OnCreatePotion`/`OnCreateSpell`/`OnEnchant`) ou au premier usage, la recette est envoyée (message `made` : nom, effets, objet de base, enchantement, charge, coût, modèle) ; l'autre PC refabrique la même forme (clone d'un modèle vanilla + effets) et mémorise la correspondance (joueur, son identifiant) → notre identifiant. L'équipement de l'avatar, les sorts rejoués et les objets posés passent par cette table. Les recettes sont renvoyées quand un joueur se connecte. Les effets scriptés ne sont pas refabricables.
- **Cheval par le moteur** (désassemblage) : la montée passe par `TryMountHorse` 0x646400 / `Character::MountHorse` 0x612240 et la descente par `Character::SetPackageDismount` 0x611D70, au lieu de la commande `Activate` (qui passait par l'IA : un PNJ agressif attaque le cheval, et la montée est annulée si le cheval ne lui appartient pas). Le cheval appartient à la base de l'avatar pendant la chevauchée (`SetOwnership`, propriétaire d'origine rétabli ensuite), l'avatar a Aggression 0, et il n'est pas retenu ni animé pendant qu'il grimpe (`sitSleepState` +0x11D ≥ 3 = assis). 3 essais, puis cheval qui suit à côté.
- **Mort du joueur** : l'avatar restait debout (`SetUnconscious` sur un acteur retenu ne joue aucune chute). Il est maintenant libéré puis « tué » (`Kill`) : étant essentiel, il s'effondre en ragdoll et reste inconscient là où il est tombé (`SetUnconscious 1` 2 s après, plus de déplacement) ; au retour du joueur : `SetUnconscious 0`, `Resurrect 1` si besoin, retenu de nouveau. Un avatar `OLANBind` (non essentiel) est juste projeté au sol (`PushActorAway`).
- **Plantage à la montée (joueur 2)** : le journal s'arrêtait avant la première ligne `[HORSE]`. Retiré l'appel « sans vérification » (`Character::MountHorse` direct) quand le moteur refuse ; le vrai cheval n'est utilisé que s'il est chargé (3D) dans la même zone et vivant, sinon copie ; avant d'appeler le moteur : processus et 3D des deux acteurs, même cellule, créature de type cheval, avatar PNJ, cheval vivant ; une ligne `[HORSE] step:` à chaque étape pour localiser un prochain plantage.
- **2e plantage cheval** (toujours avant la 1re ligne `[HORSE]`) : la lecture de la cellule du vrai cheval (`GetCellKey`) plantait quand ce cheval, déplacé par l'ancienne synchro des PNJ, gardait un pointeur vers une cellule déchargée : `GetCellKey` est maintenant protégé (SEH, type de cellule vérifié) et le vrai cheval n'est examiné que s'il a un 3D et une cellule. Option `[Avatar] Horse=` : 0 chevaux ignorés, 1 montée par le moteur (défaut), 2 cheval qui suit à côté sans montée. **Parade** : `BlockIdle` boucle dans le haut du corps et `Idle` ne l'arrête pas : 400 ms après la fin de la parade, si elle joue encore, le 3D est reconstruit (état de l'arme conservé), avatar et PNJ pilotés.
- **Sorts** (journaux) : depuis la v0.20 les sorts sur soi arrivaient avec cible « - » (le moteur n'en donne pas) et étaient lancés vers le marqueur : un sort dont tous les effets sont de portée « soi » est lancé sur l'avatar lui-même (`Cast`, comme en v0.18) ; les sorts contact/distance sans cible passent par `MagicCaster::CastMagicItem` (0x699190) visé sur le marqueur, la commande console `Cast` (IA d'un acteur retenu, qui jouait une attaque) restant un repli. **Enregistreur de plantage** : `SetUnhandledExceptionFilter` écrit `[CRASH]` (adresse, module+décalage, registres, adresses de retour de la pile, étape du plugin en cours `g_step`) avant le gestionnaire du jeu ; `[HORSE] state:` est écrit dès réception d'un état avec cheval.
- **Cause des plantages « cheval »** : `,"hr":"XXXXXXXX"` (16 caractères + fin) écrit par `sprintf_s` dans un tampon de 16 octets dans `SendPlayerState` : le CRT appelle son gestionnaire de paramètre invalide, qui termine le jeu sans exception (rien dans `[CRASH]`, rien d'envoyé). Ça plantait le PC du joueur qui monte, quel qu'il soit, depuis la version qui a ajouté `hr`. Tampon porté à 32, et `_set_invalid_parameter_handler` écrit désormais `[CRASH] invalid CRT parameter` et laisse le jeu continuer. Contrôle de tous les `sprintf_s` : trois autres tampons agrandis (apparence avec squelette long, fiche perso avec beaucoup d'or, recette d'objet fabriqué à nom long). En plus : un PNJ piloté que quelqu'un monte ici est relâché immédiatement (plus de téléport du cheval sous le joueur) ; le repli « code d'action 2/3 = AttackRight » supprimé (coup d'épée fantôme après un sort ou un tir à l'arc) ; sorts sur soi : l'effet visuel du premier effet est aussi joué (`PlayMagicEffectVisuals`).
- **Sorts par le moteur** (désassemblage) : `CastMagicItem` 0x699190 ne fait que mettre le sort en attente et lancer l'animation (`StartCast` 0x5F3E00) ; le projectile/les effets sont libérés par le gestionnaire de clé d'animation, qui **ne fait rien sur un acteur retenu** (lifeState +0xB0 == 5) ; de plus la cible doit être un `MagicTarget` (virtuel vtable +0x124), pas la référence. Séquence appliquée : `SetRestrained 0` (0x5E8E60), sort en attente effacé (HighProcess+0x144, 0x629370), `CanCast` 0x5F44A0 (magie insuffisante → +coût puis nouvel essai), `CastMagicItem` avec le vrai MagicTarget (soi, cible, ou marqueur de visée), retenu de nouveau 2,5 s plus tard. Les animations `Cast*` ne sont plus rejouées par `PlayGroup` (le moteur les joue avec le sort). Repli : `Cast` console + `PlayMagicEffectVisuals`.
- **Prise de contrôle locale d'un PNJ** (gardes, dialogues, combats) : la prime partagée ne suffit pas (chez l'hôte aucun garde n'a vu le crime). Le client prend la main sur un PNJ qui s'occupe de son joueur : garde à moins de 2500 unités quand le joueur a une prime, PNJ qui parle à moins de 400, PNJ en combat visant le joueur à moins de 1500. Il le libère de la marionnette (IA locale), l'envoie dans un message `npcclaim` (même format que `npcs`) et l'hôte le suit comme un client suit l'hôte ; l'hôte cesse de le partager tant que la réclamation est fraîche (3 s) et la refuse si le PNJ s'occupe de son propre joueur. Dégâts et sorts suivent le PC qui pilote. Vérifié dans les journaux : la monture par le moteur fonctionne (« is seated on horse ») et la prime est bien partagée (250 → 500).
- Relecture avant test : rotation des acteurs écrite dans le nœud 3D comme le fait `SetAngle` ; côté client, les créatures locales (tirées au sort, invoquées) près de l'hôte sont cachées pour ne pas doubler celles de l'hôte, et réaffichées 10 s après son départ ; un livre lu puis pris est bien partagé (objet surveillé 15 s) ; un objet posé par l'autre n'est jamais confondu avec le nôtre du même type ; météo en transition douce (`SetWeather`) ; le serveur envoie quand même une position par seconde en TCP aux joueurs en UDP (filet de sécurité).

## v0.19 — voyage rapide, arme en main, PNJ qui glissaient

- Voyage rapide / portes : le jeu efface la copie de l'avatar quand sa zone est déchargée. Le mod s'arrêtait sur « avatar introuvable » ; il en recrée maintenant un à côté de toi.
- Arme et arc : l'animation de dégainer est jouée, puis à la fin l'état « arme sortie » du moteur est réglé et le personnage est redessiné (`Update3D`) : le jeu place l'arme dans la main (ou au fourreau) d'après cet état, comme au chargement d'une sauvegarde. Petit clignotement possible.
- PNJ et avatar qui glissaient : toutes les 0,5 s, le mod vérifie que l'animation de marche/course attendue joue encore et la relance si le moteur l'a remplacée.

## v0.18 — boule de feu, saut, dégainer, PNJ fluides, apparence corrigée

- Sorts : envoyés au moment du lancer (`OnMagicCast`) et plus à l'impact : une boule de feu qui ne touche rien était perdue. L'avatar relance le sort avec la fonction de lancer du jeu (`MagicCaster::CastMagicItem`, 0x00699190) sans cible : le projectile part devant lui. Les sorts sur soi gardent `Cast`.
- Dégainer/rengainer : le jeu ne met l'arme dans la main qu'au moment clé de l'animation, et seulement si l'action en cours de l'acteur est « dégainer » (`currentAction` 0x1F4 = 0, séquence en 0x1F8). L'avatar et les PNJ copiés jouent l'animation avec cette action ; l'IA n'est plus libérée (elle rengainait aussitôt).
- Saut : détecté aussi par la vitesse verticale (> 230 unités/s), le drapeau de saut du moteur n'apparaissant jamais.
- PNJ côté client : déplacés à chaque image entre les deux dernières positions reçues (100 ms de retard), comme l'avatar, au lieu de sauter 10 fois par seconde.
- Apparence : la longueur et la couleur des cheveux (grands nombres) étaient refusées à la lecture, donc l'apparence n'était jamais appliquée. Corrigé.

## v0.17 — sorts, chevaux, apparence du personnage

- Sorts : quand un sort atteint sa cible (événement xOBSE `OnMagicApply`), l'autre PC fait lancer le même sort au même lanceur (ton avatar, ou le même PNJ côté client) sur la même cible avec `Cast` : projectile, effets visuels et sons du jeu. Les dégâts de ce sort rejoué sont rendus aussitôt : seuls comptent ceux du PC d'origine (déjà partagés en v0.16). Les autres effets (paralysie, lumière…) s'appliquent vraiment.
- Chevaux : la position envoie le cheval monté (`horse`). L'autre PC crée une copie du même cheval sous l'avatar, qui monte dessus en l'activant ; c'est alors le cheval qui suit la position et galope. Si le jeu refuse la montée, le cheval marche à côté de l'avatar (journal `[HORSE]`). Quand tu descends, l'avatar descend et la copie est supprimée.
- Apparence : race, cheveux (forme, longueur, couleur), yeux, squelette et visage (coefficients FaceGen) du personnage créé sont envoyés (`look`) et copiés sur l'avatar automatique, qui est ensuite redessiné (`Update3D`). Renvoyé quand un joueur arrive ou quand l'apparence change.
- Journal : `[SPELL]`, `[HORSE]`, `[LOOK]`. Serveur, deux PC et bot d'écho en v0.17.

## v0.16 — vie, magie, fatigue et dégâts partagés

- Arme : l'inversion est corrigée. Le moteur bascule l'état « arme sortie » pendant l'animation de dégainer ; la v0.15.1 mettait l'état final avant, donc l'animation l'inversait. Maintenant on part de l'état opposé et l'animation le bascule, comme le jeu.
- Joueurs : vie, magie et fatigue (actuelles et max) envoyées avec la position (`stats`). L'avatar affiche les mêmes valeurs (vise-le pour voir sa barre de vie). L'avatar automatique est essentiel : il ne meurt pas chez toi.
- Coups sur l'avatar (PNJ hostile ou l'autre joueur) : les dégâts partent au vrai joueur (`hit`), qui les prend dans sa partie.
- PNJ : l'hôte envoie leur vie et leur état de combat (attaque, sort, blocage, arme sortie). Le client les applique et rejoue leurs attaques.
- Coups du client sur un PNJ : envoyés à l'hôte (`npcdmg`), qui les applique ; le PNJ attaque alors l'avatar du joueur qui l'a frappé. Un coup reçu chez le client d'un PNJ piloté par l'hôte est rendu (l'hôte décide), pour ne pas compter deux fois.
- Journal : lignes `[COMBAT]` et `[STATS]`.
- Le serveur, les deux PC et le bot d'écho doivent être en v0.16.

## v0.15.1 — avatar automatique, arme en main, PNJ plus stables

- Plus besoin d'`OLANBind` : dès que l'autre joueur est connecté, son avatar est créé à côté de toi (`PlaceAtMe`), homme ou femme comme lui. Il est supprimé à la déconnexion, et les copies restées dans une sauvegarde sont effacées au chargement.
- `AutoConnect=1` dans les deux `OblivionLAN.ini` : la connexion se fait seule au chargement de la partie.
- Réglages `[Avatar]` : `Auto=1`, `Male=000245A6` (TestIMMale), `Female=00023188` (TestKKWoman), des PNJ de test d'Oblivion.esm sans script ni faction. `OLANBind` sur un PNJ le remplace ; `OLANUnbind` coupe l'avatar automatique jusqu'au prochain lancement.
- Arme : l'état « arme sortie » du moteur (octet `process+0x115`, trouvé dans Oblivion.exe) est réglé sur l'avatar, qui est libéré 1,5 s pour dégainer/rengainer.
- Tourner sur place : les drapeaux de déplacement que le moteur met sur l'avatar sont effacés quand l'autre joueur est immobile (journal : `engine movement flags ... cleared`).
- PNJ côté client : remis en place dès qu'ils s'écartent de 16 unités (au lieu de toutes les 2 s), animation Idle forcée, `SetRestrained 1` répété toutes les 5 s.

## v0.15 — attaques, sorts, discrétion, arme sortie

- L'avatar rejoue tes actions : attaques (normales et puissantes), tir à l'arc, sorts (soi, contact, cible), blocage, esquives, sauts, recul.
- Discrétion : l'avatar s'accroupit avec toi (`SetForceSneak`).
- Arme sortie / rangée : l'avatar sort ou range son arme (`SetAlert` + animation Equip/Unequip). Il a la même arme grâce à la synchro d'équipement.
- Seulement visuel : pas de dégâts, pas d'effet de sort, pas de flèche tirée.
- Journal : lignes `[ACTION] local: ...` (ce que tu fais) et `[ACTION] avatar ...` (ce que l'avatar rejoue).
- Les deux PC et le serveur doivent être en v0.15 (le serveur v0.14 refuse les nouveaux messages).

## v0.14.1 — avatar entre les quartiers / mondes

- Un PNJ ordinaire ne peut pas être déplacé (`MoveTo`) vers un autre « monde » quand sa zone n'est pas chargée. C'est le cas de chaque quartier de la Cité impériale. Après deux `MoveTo` sans effet, la DLL crée une copie du même PNJ à côté de toi (`PlaceAtMe`) et la prend comme avatar. L'équipement est réappliqué sur la copie.
- L'ancienne copie est supprimée (`Disable` + `MarkForDelete`). Le PNJ choisi au départ retrouve sa vie normale.
- Comme la copie est un double du même PNJ, choisis un PNJ quelconque (garde, passant) plutôt qu'un PNJ nommé.
- Journal : `[AVATAR] … is stuck …; spawning a copy here`, puis `[AVATAR] Now using copy FF…`.
- Si un PC reçoit des PNJ alors qu'il n'est pas en `Role=client`, le journal l'indique (`[NPC] WARNING …`).

## v0.14 — PNJ synchronisés (première version)

Un PC est l'**hôte** des PNJ, l'autre est **client** (`OblivionLAN.ini`, section `[NPC]`, `Role=host` ou `Role=client`). PC 1 = host, PC 2 = client.
- **Hôte** : 10 fois par seconde, il envoie la position et l'orientation des PNJ et créatures chargés autour de son joueur : au maximum 40 (`Max`), dans un rayon de 4000 unités (`Range`), les plus proches d'abord. Ses PNJ vivent normalement (IA, routines, combats).
- **Client** : quand il est dans la même cellule que l'hôte, ces PNJ sont figés (`SetRestrained 1`, leur propre IA s'arrête) puis placés et animés d'après l'hôte. Les deux joueurs voient donc les PNJ aux mêmes endroits. Quand l'hôte ne les envoie plus depuis 3 s (autre cellule, trop loin), ils retrouvent leur IA.
- **Morts** (dans les deux sens, grâce à l'événement xOBSE `OnDeath`) : un PNJ tué sur un PC est tué (`Kill`) sur l'autre.
- Le PNJ choisi comme avatar et les PNJ morts ne sont jamais pilotés comme PNJ.
- **Pas encore synchronisé** : les dégâts d'un combat en cours (chaque PC calcule les siens jusqu'à la mort), l'agressivité, les dialogues, les objets ramassés, les portes et coffres, les créatures ajoutées en cours de jeu (ID `FF…`). Les créatures « niveau » peuvent être d'une espèce différente sur chaque PC.
- Journal : `[NPC] host: sharing N NPCs …`, `[NPC] client: N NPCs driven by the host …`, `[NPC] … died … -> sent`, `[NPC] Kill …`.

## v0.13.1 — avatar caché hors de ta cellule

- Validé à 2 PC via Radmin VPN.
- Quand l'autre joueur est dans une autre cellule (porte, voyage rapide), trop loin, sur un écran de chargement ou déconnecté, son avatar disparaît (commande `Disable`). Il réapparaît (`Enable`) dès que l'autre joueur revient dans ta cellule. Avant, il restait figé devant la porte en jouant sa dernière animation.
- Juste après `OLANBind`, le PNJ disparaît si l'autre joueur n'est pas encore connecté ou pas au même endroit : c'est normal.
- `OLANUnbind` réaffiche toujours le PNJ. Ne sauvegarde pas pendant qu'il est caché.

## v0.13 — animations et mouvement fluide

- L'avatar est placé 30 fois par seconde (`ApplyHz=30`), en interpolant entre les deux dernières positions reçues, avec 100 ms de retard. Il avance en continu au lieu de sauter.
- Chaque PC déduit l'allure de son joueur de sa vitesse et de sa direction par rapport à son regard : `idle`, `walk`, `run`, `back`, `left`, `right`, et leurs versions en course. Seuils : moins de 30 unités/s = immobile, plus de 200 = course.
- L'avatar joue le groupe d'animation correspondant avec `PlayGroup` (`Forward`, `FastForward`, `Backward`, `Left`, `Right`…), seulement quand l'allure change.
- Validé en jeu (1 PC + bot) : l'avatar suit les animations, sans clignotement entre deux allures.
- Journal : `[ANIM] local movement: …` (ton allure détectée, avec la vitesse) et `[ANIM] avatar …` (animation lancée sur le PNJ).

## v0.12 — synchro des quêtes

Quand une quête avance chez un joueur, l'autre passe à la même étape avec la commande du jeu `SetStage`. Le journal, les scripts de l'étape et les récompenses s'appliquent donc aussi chez lui.
- Toutes les secondes, la DLL compare l'étape de chaque quête à la précédente, et envoie celles qui ont avancé.
- Une étape reçue n'est appliquée que si la quête est à une étape plus basse sur ce PC, ce qui évite les boucles.
- Seule la progression faite pendant la connexion est partagée. À la connexion ou au chargement d'une sauvegarde, les étapes actuelles sont juste enregistrées : pas de rattrapage automatique entre deux sauvegardes différentes.
- Les deux joueurs doivent avoir les mêmes mods dans le même ordre.
- `OblivionLAN.ini`, section `[Quests]` : `Sync=0` coupe la synchro, et `Exclude=` liste les ID de quêtes à ne jamais partager, séparés par des virgules.
- `quests_list.txt` liste les 390 quêtes d'Oblivion.esm avec leur ID et leurs étapes. Pour un autre plugin : `py -3 tools\list_quests.py <fichier.esp> <index du mod>`.

Test sur un PC :
1. Serveur lancé, puis `OLANConnect` dans le jeu. Attends 2 s : la ligne `[QUEST] Tracking … quests` apparaît dans le journal.
2. Lance `client\SEND_QUEST_TEST.bat`. Il simule l'autre joueur qui passe MS02 « Where Spirits Have Lease » à l'étape 10.
3. Ton journal de quêtes doit afficher la quête, et le journal du plugin `[QUEST] SetStage MS02 10 from peer … -> stage now 10`.
4. Fais avancer une quête toi-même : le journal doit afficher `[QUEST] Sent …`.
5. Ne sauvegarde pas : MS02 serait démarrée dans ta partie.

## v0.11 — synchro de l'équipement

L'avatar porte les mêmes armures, vêtements, armes, flèches et torche que l'autre joueur.
- Chaque PC envoie la liste de ce que porte son joueur dès qu'elle change (vérifié chaque seconde), et toutes les 5 s.
- L'avatar retire ce qui n'est pas dans la liste, reçoit les objets manquants et les équipe. Toutes les 2 s, la DLL vérifie et corrige si l'IA du PNJ a changé de tenue.
- Validé en jeu (1 PC + bot d'écho) : l'avatar prend la tenue et suit les changements.
- v0.11.1 : les objets ne sont plus verrouillés, parce que le verrou empêchait aussi de les retirer et le PNJ gardait sa première tenue.
- Les objets créés en jeu (enchantés ou sur mesure, ID `FF…`) n'existent pas sur l'autre PC : ils sont ignorés.
- Les deux PC doivent avoir les mêmes mods dans le même ordre, sinon les ID d'objets ne correspondent pas.
- `OLANEquip` écrit dans le journal ce que porte ton perso (ou le PNJ sélectionné).
- Pour ajouter un objet, la DLL tente d'abord la commande console `AddItem`. Si elle n'a aucun effet, elle passe à la fonction du moteur et l'indique dans le journal (`[EQUIP] … switching to engine AddItem`).

## État (v0.10.2, 1er novembre 2026)

Testé dans le jeu sur un PC avec le bot d'écho : le PNJ suit le joueur et passe les portes avec lui.
Pas encore testé entre 2 PC en LAN.

Historique des correctifs :
- v0.10.1 : `0001C352.SetPos …` (ID en préfixe) ne marche pas via xOBSE ; les commandes sont lancées avec le PNJ comme cible.
- v0.10.2 : l'IA du PNJ le faisait ressortir par la porte ; sa cellule est vérifiée à chaque tick et il est replacé 10 fois par seconde.
- `RunScriptLine2` renvoie « échec » même quand la commande marche : ce résultat est ignoré.
