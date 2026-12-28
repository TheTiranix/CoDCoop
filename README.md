# Call of Duty Coop

Play the **Call of Duty 1 (2003)** campaign, the **United Offensive** expansion and the **Call of Duty 2** campaign in co-op with friends: up to 4 players, through Steam, over the internet by IP, or on a local network.

**[⬇ Download the installer](https://github.com/TheTiranix/CoDCoop/releases/latest)**

## Features

- **The original campaign, together.** One player hosts: the mission runs on their PC, with the game's own AI, scripts and objectives. The others join their game and play it with them.
- **Down, not dead.** If you get killed you go down, and a teammate revives you by holding *Use* for 3 seconds. If everyone goes down, you go back to the last checkpoint.
- **Mission after mission.** When the host moves on to the next level, everyone else follows automatically.
- **Saves and checkpoints.** When the host loads a game, goes back to a checkpoint or restarts the level, everyone reloads with them. Each teammate comes back where they were in that save, with their own health and weapons.
- **The story follows the host.** The places that move the mission forward (where the squad waits for you, the area that starts the next attack) only count when the host walks into them, like in single player. If the squad stays put, the host has to go there.
- **Vehicles.** Teammates ride along with the host and can shoot from the vehicle. On tanks they ride on top with an infantry weapon, and enemies leave them alone while the host drives.
- **Guns and turrets.** Teammates can use mounted machine guns, and a level that waits for "the player" on a turret accepts any of you. Anti-aircraft and anti-tank guns are for one player: when the host gets on one, the others stay free.
- **Weapons and ammo.** Teammates pick up weapons, ammo, grenades and Panzerfausts from the map.
- **Nobody gets left behind.** Anyone who stays too far from the host for a few seconds reappears right behind them. Joining a mission in progress puts you next to the host.
- **Steam or IP.** With Steam there are no ports to open: your friends see you in the menu and join with one click.
- **Drop in, drop out.** If someone disconnects, or their game gets stuck on a menu or an error, the host keeps playing and frees their slot. They can join again from the Co-op menu.
- **The pause menu doesn't stop the game** while teammates are connected.
- **On screen.** Teammates show up on the compass (not yet in United Offensive), with messages when someone is down or being revived. A teammate who is down is a blinking red cross on the compass, in United Offensive too, so you know where to go. Each teammate looks like a soldier of that campaign (American, British or Soviet).
- **United Offensive too.** The same install works for the expansion if it is in the same folder: start `CoDUOSP.exe` and use its Co-op menu.
- **Call of Duty 2 too.** Same idea for the Call of Duty 2 campaign: see [Call of Duty 2](#call-of-duty-2) below.
- **Same difficulty as the game.** Friendly fire is off by default and can be turned on in the Co-op menu.
- **No collisions between teammates.** Players can walk through each other, so nobody gets stuck when spawning together.

## Requirements

- **Call of Duty 1 version 1.5** for Windows, on every PC that will play.
- For the expansion: **United Offensive version 1.41**, installed in the same folder.
- For Call of Duty 2: **patch 1.2 or 1.3** (the Steam version is already 1.3). Single player shows 1.2 even with patch 1.3, because 1.3 only changed multiplayer.
- The mod installed on all of those PCs.

## Install

1. Download `Install-CoD-Coop.exe` from the [latest release](https://github.com/TheTiranix/CoDCoop/releases/latest).
2. Run it and accept the game folder (the one with `CoDSP.exe`, or `CoD2SP_s.exe` for Call of Duty 2). If it can't find it, it lets you choose it.
3. If Windows shows "Windows protected your PC", click **More info** → **Run anyway** (the installer is not signed).

The installer copies `ddraw.dll`, `codcoop_core.dll`, `steam_api.dll`, `main\pakz_coop.pk3` and a `CoD Coop README.txt` into the game folder, plus `uo\pakz_coop.pk3` if United Offensive is there. If there was already a `ddraw.dll` or `steam_api.dll` from another program, it keeps it with `.bak` added to the name.

## Play

1. Start Call of Duty as usual and open **Co-op** in the main menu.
2. **Host:** click **Host game**.
3. **Everyone else:** click **Join <name>** (Steam friends) or type the host's IP and click **Join**. You wait in the lobby: the Co-op window lists everyone who joined.
4. **Host:** pick **New Game** or **Load Game**. The others load the same mission and come in by themselves.

You can also join after the mission started: your game loads the host's mission and you come in next to the host.

In the same menu (also during the game, from the pause menu):
- **Friendly fire: Yes/No** is decided by the host.
- **Disconnect** leaves the co-op game: a player who joined goes back to the main menu; if the host clicks it, everyone else goes back to the menu and the host keeps playing alone.

### Through Steam (no ports to open)(experimental)

- Everyone needs Steam and the game running.
- When the host starts a game, their Steam friends get a **Join <name>** button in the Co-op menu.
- You can also use the Steam friends list: right-click the host → **Join Game** (with the game already running).
- If you start the game from Steam (Steam version), Steam shows you playing that game. If you start it outside Steam (CD or other versions), Steam shows "Playing Spacewar": that is expected, co-op uses that Steam test app (AppID 480) to connect.
- Through Steam you only see and join friends who started the game the same way: everyone from Steam, or everyone outside Steam. If not, join by IP.

### Over the internet by IP

- The host opens **UDP port 28960** on their router (forwarded to their PC) and gives the others their public IP.
- On the same home network the host's local IP is enough (`ipconfig`).
- If you can't open ports: use a virtual network program (for example Radmin VPN or ZeroTier) and the IP it gives the host.

### Console commands

| Command | What it does |
|---|---|
| `coophost [port]` | Hosts a game (port 28960 if not given) |
| `coopjoin <ip>[:port]` | Joins the game at that IP |
| `coopjoin steam:<SteamID>` | Joins that player's game through Steam |
| `set coop_friendlyfire 1` | Turns friendly fire on (on the host) |
| `coopleave` | Leaves the co-op game (same as the Disconnect button) |

## Call of Duty 2

The Call of Duty 2 campaign works the same way: the host runs the mission and up to 3 friends join it.

1. Start Call of Duty 2 (single player) and open **Co-op** in the main menu.
2. **Host:** click **Host game**.
3. **Everyone else:** click **Join <name>** (Steam friends) or type the host's IP and click **Join**. You wait in the lobby, with everyone who joined listed in the Co-op window.
4. **Host:** start or load a mission as usual (New Game, Mission Select, Resume). The others load it and come in by themselves, also if they join later.

- **Steam:** same as in Call of Duty 1 (no ports to open; everyone starts the game from Steam, or everyone outside Steam). Friends can also join from the Steam friends list (right-click the host → **Join Game**).
- **By IP:** connections use **UDP port 28962** (the host opens it on their router when playing over the internet, or uses a virtual network such as Radmin VPN or ZeroTier).
- Teammates see each other (standing, crouching, prone, with the weapon in hand), shoot, ride the host's vehicles, show up on the compass (as a blinking red cross when they are down) and revive each other.
- Teammates pick up weapons, grenades and ammo from the map. If the host doesn't have a weapon yet, the last one of that kind is left for them, in case the mission needs it.
- When a level moves the host (a cutscene, a jump to another spot), teammates go with them. Restart Level and checkpoints reload everyone.
- It works even if your game and the host's have different patches or mods that load the models in a different order.
- The pause menu does not stop the game while teammates are connected. The **Co-op** window (also from the pause menu) has **Friendly fire** (the host decides) and **Disconnect**.
- Console: `coop2host`, `coop2join <ip>`, `coop2join steam:<SteamID>`, `coop2leave`, `set coop2_friendlyfire 1`.
- Uninstall: delete `ddraw.dll`, `cod2coop.dll`, `steam_api.dll` and `main\zz_coop2.iwd` from the Call of Duty 2 folder (and remove `.bak` from `ddraw.dll.bak` or `steam_api.dll.bak` if there are any).

## Reporting a problem

The mod writes a log in the game folder (the one with `CoDSP.exe` or `CoD2SP_s.exe`). Send it with your report:

- Call of Duty 1 and United Offensive: `codcoop.log`.
- Call of Duty 2: `cod2coop.log`.
- If the game crashed and you opened it again, also send `codcoop_previous.log` (or `cod2coop_previous.log`): it is the log of the session before.

The log has the mod version, what each player did, errors shown by the game, crashes and why a mission failed. If the game is installed in `Program Files` and you cannot find the log there, look in `%LOCALAPPDATA%\VirtualStore\Program Files (x86)\` followed by the game's folder.

If a level gets stuck without failing (the squad doesn't move on, a door never opens), the host should open the pause menu before quitting: the log then lists where every allied soldier is. Tell us the map and more or less where each of you was.

## Known issues

- **"Server time went backwards" when moving on to a new map** (Call of Duty 1 and United Offensive). It can happen to a teammate who finishes loading while the host is still on the "click to start" screen. Join again from the Co-op menu; the host can avoid it by clicking to start right away.
- **Linux (Proton).** The game has to load the mod's DLLs instead of Wine's: add `WINEDLLOVERRIDES="ddraw=n,b;steam_api=n,b" %command%` to the launch options. If no `codcoop.log` appears in the game folder after playing, also try `PROTON_NO_D7VK=1` (GE-Proton 11-13 and later use their own `ddraw.dll`).

## Uninstall

Delete `ddraw.dll`, `codcoop_core.dll`, `steam_api.dll`, `main\pakz_coop.pk3`, `uo\pakz_coop.pk3` and the `codcoop_tmp` folder from the game folder. If there are `.bak` files (`ddraw.dll.bak`, `steam_api.dll.bak`), remove the `.bak` from their names.

## How it works

Under the hood, CoD1's single player is a Quake 3 server and client in the same process. The mod replaces `ddraw.dll` to hook into the game: the host runs the real mission and the others connect to its server as clients, over UDP or through the Steam network. Technical notes (in Spanish) are in [notes/ARQUITECTURA.md](notes/ARQUITECTURA.md).

## Building

You need 32-bit MinGW-w64 (i686), Python 3 and the 32-bit `steam_api.dll` from the Steamworks SDK.

1. Put a copy of the game in `game\` (not included in the repo) and set the MinGW and `steam_api.dll` paths in `build.bat`.
2. Run `build.bat`. It builds `build\ddraw.dll`, `build\codcoop_core.dll`, `build\cod2coop.dll`, `game\main\pakz_coop.pk3` and the installer `build\Install CoD Coop.exe`. For Call of Duty 2, put a copy of it in `game2\`: the build also copies the mod there and makes `game2\main\zz_coop2.iwd`.

## License

[MIT](LICENSE). Call of Duty belongs to Activision and `steam_api.dll` belongs to Valve: they are not part of this code.
