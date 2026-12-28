// CoD2 (CoD2SP_s.exe 1.2, el ultimo de un jugador: el parche 1.3 es solo multijugador), en prueba. El servidor de un jugador reserva un solo cliente: esto lo amplia a 4 y
// agrega una red UDP propia. Lo carga ddraw.dll (loader.cpp) desde la carpeta del juego.
//   coop2host            el que tiene la partida (puerto UDP 28962)
//   coop2join <IP>       se une a esa IP (127.0.0.1 si no hay; mismo mapa cargado)
// El cliente de CoD2 no recibe paquetes: el servidor le arma el snapshot como mensaje (SV_SendClientSnapshot) y se lo
// pasa directo al parser (CL_ParseServerMessage). El host arma ese mismo mensaje para cada remoto y lo manda por UDP;
// el que se une congela su juego local y le pasa a su parser lo que llega.
#include <winsock2.h>
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <initializer_list>
#include "crashlog.h"
#include "hook.h"
#include "steam.h"
#include "lobby.h"
#include "compass.h"

namespace {
constexpr int MAX_CLIENTS = 4;
constexpr int CLIENT_SIZE = 0xaa08;   // client_t (svs.clients, SV_Startup 0x448eb0)
constexpr int GCLIENT_SIZE = 0x86b8;  // gclient_t (level.clients)
constexpr int GENTITY_SIZE = 0x1fc;   // g_entities en 0x1b15f00
constexpr uintptr_t G_ENTITIES = 0x1b15f00, GE_CLIENT = 0xfc, GC_CONNECTED = 0x85c0;
constexpr uintptr_t LEVEL_CLIENTS = 0x1c60500, LEVEL_NUM_ENTITIES = 0x1c6050c, LEVEL_MAXCLIENTS = 0x1c6052c;
constexpr uintptr_t SV_GENTITIES_NUM = 0x82242c, SV_GAMECLIENTS = 0x822430;
constexpr uintptr_t SVS_CLIENTS = 0x825508;
// client_t: +4 bloque de comandos del servidor {largo, secuencia, ack, texto[0x2000], offsets[256]} (0x240c bytes),
// +0x2410 ultimo usercmd (0x30), +0x2440 gentity, +0x2444 playerState del snapshot, +0xaa04 mensajes mandados
constexpr int CL_BLOCK = 4, BLOCK_SIZE = 0x240c, BLOCK_TEXT = 0xc, BLOCK_OFFSETS = 0x200c;
constexpr int CL_LASTUSERCMD = 0x2410, CL_GENTITY = 0x2440, CL_MESSAGES = 0xaa04, USERCMD_SIZE = 0x30;
constexpr int SNAP_MAX = 0x4000;  // msg_t de SV_SendClientSnapshot (0x44b180)

// G_InitGame: `mov [sv.num_entities], ebp` (ebp = 1) despues de armar level.clients y antes de cargar el mapa
constexpr uintptr_t INIT_CLIENTS_AT = 0x4d9be9;
constexpr uintptr_t CLIENT_THINK = 0x4e7ee0, LOCAL_THINK_CALL = 0x409f76;  // ClientThink: EAX = cliente
constexpr uintptr_t CLIENT_BEGIN = 0x4e8fe0;                               // EAX = cliente
constexpr uintptr_t PATH_INIT_CALL = 0x4e8f48;                             // en ClientConnect
// SV_FinishFrame (0x44a900): comandos del servidor al cliente local y su snapshot
constexpr uintptr_t RELIABLE_CALL = 0x44a93a, CL_DELIVER_COMMANDS = 0x40f580;  // EBX = bloque
constexpr uintptr_t SNAPSHOT_CALL = 0x44a951, SV_SEND_SNAPSHOT = 0x44b180;     // EDI = client_t
constexpr uintptr_t SV_BUILD_SNAPSHOT = 0x44b0c0;  // EAX = client_t
constexpr uintptr_t CGAME_SNAP_CALL = 0x44a96e;    // el cliente procesa el snapshot (0x4a4330) y copia los estados
constexpr uintptr_t SV_WRITE_SNAPSHOT = 0x44af00;  // ESI = msg, EDX = client_t
constexpr uintptr_t CL_PARSE_MESSAGE = 0x40cf00;   // ESI = msg, EAX = numero de mensaje
constexpr uintptr_t G_RUN_FRAME = 0x4da970;        // int (int parcial, int limite); 1 = frame terminado

auto Com_Printf = (void(__cdecl*)(const char*, ...))0x42c130;
auto Cmd_AddCommand = (void(__cdecl*)(const char*, void (*)()))0x41bb00;
auto ClientConnect = (int(__cdecl*)(int))0x4e8f40;
auto Dvar_FindVar = (uint8_t*(__cdecl*)(const char*))0x431260;  // valor en +8

const char* MapName()
{
    uint8_t* d = Dvar_FindVar("mapname");
    const char* name = d ? *(const char**)(d + 8) : nullptr;
    return name ? name : "";
}

// el mapa del nivel que corre aca, o "" sin nivel (menu): mapname queda con el ultimo mapa despues de salir
const char* LevelMap()
{
    uint8_t* d = Dvar_FindVar("sv_running");
    return d && d[8] ? MapName() : "";
}

void Cbuf_AddText(const char* text)
{
    asm volatile("call *%1" : "+a"(text) : "r"((uintptr_t)0x41afc0) : "ecx", "edx", "memory");
}

// linea de estado de la ventana Co-op (ui/cod2_coop_popmenu.menu); tambien va a la consola
void Status(const char* fmt, ...)
{
    char text[200], cmd[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    for (char* c = text; *c; ++c)
        if (*c == '"' || *c == ';' || *c == '\n') *c = ' ';
    snprintf(cmd, sizeof cmd, "set ui_coop2_status \"%s\"\n", text);
    Cbuf_AddText(cmd);
    Com_Printf("^2COOP: %s\n", text);
}

struct Msg {  // msg_t
    int overflowed;
    uint8_t* data;
    int maxsize, cursize, readcount, bit;
};

#ifndef COOP_VERSION
#define COOP_VERSION "dev"  // build.bat pone la de git describe
#endif

alignas(16) uint8_t g_clients[MAX_CLIENTS * GCLIENT_SIZE];
FILE* g_log;

void Log(const char* fmt, ...)
{
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

uint8_t* Entity(int n) { return (uint8_t*)G_ENTITIES + n * GENTITY_SIZE; }
uint8_t* Client(int n) { return *(uint8_t**)SVS_CLIENTS + n * CLIENT_SIZE; }
uint8_t* GClient(int n) { return g_clients + n * GCLIENT_SIZE; }

// Los jugadores tienen CONTENTS_BODY (ent+0xc0) y el clipmask del Pmove lo incluye: dos jugadores en el mismo lugar
// (el remoto aparece donde esta el host) quedaban trabados. Mientras uno se mueve, los demas jugadores no son solidos.
constexpr int GE_CONTENTS = 0xc0;
uint32_t g_thinkContents[MAX_CLIENTS];  // los de los demas mientras uno piensa (para los disparos con fuego amigo)
int g_thinking = -1;
void ClientThink(int n)
{
    uint32_t* saved = g_thinkContents;
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        saved[i] = *(uint32_t*)(Entity(i) + GE_CONTENTS);
        if (i != n) *(uint32_t*)(Entity(i) + GE_CONTENTS) = 0;
    }
    g_thinking = n;
    int num = n;
    asm volatile("call *%1" : "+a"(num) : "r"(CLIENT_THINK) : "ecx", "edx", "memory");
    g_thinking = -1;
    for (int i = 0; i < MAX_CLIENTS; ++i)
        if (i != n) *(uint32_t*)(Entity(i) + GE_CONTENTS) = saved[i];
}

// Las balas (Bullet_Fire_Extended 0x531340) trazan con 0x44bf00 en 0x5313db, dentro del ClientThink del que dispara,
// cuando los demas jugadores no son solidos: con fuego amigo, durante esa traza vuelven a serlo.
bool FriendlyFire();
bool g_shotSolid;
extern "C" void __cdecl Cod2_ShotBegin()
{
    if (g_thinking < 0 || !FriendlyFire()) return;
    for (int i = 0; i < MAX_CLIENTS; ++i)
        if (i != g_thinking) *(uint32_t*)(Entity(i) + GE_CONTENTS) = g_thinkContents[i];
    g_shotSolid = true;
}
extern "C" void __cdecl Cod2_ShotEnd()
{
    if (!g_shotSolid) return;
    for (int i = 0; i < MAX_CLIENTS; ++i)
        if (i != g_thinking) *(uint32_t*)(Entity(i) + GE_CONTENTS) = 0;
    g_shotSolid = false;
}
void ClientBegin(int n) { asm volatile("call *%1" : "+a"(n) : "r"(CLIENT_BEGIN) : "ecx", "edx", "memory"); }

// ---------- red ----------
constexpr uint16_t PORT = 28962;
constexpr uint32_t MAGIC = 0x504f4332;  // "2COP"
enum : uint8_t { M_JOIN = 'J', M_ACCEPT = 'A', M_FULL = 'F', M_CMD = 'C', M_SNAP = 'S', M_REJOIN = 'R', M_PING = 'P',
                 M_BYE = 'B' };
// Si no llega nada de un remoto en 15 s el host lo saca; si no llega nada del host en 20 s el que se une vuelve al
// menu. Sin nivel corriendo (carga, pausa) cada lado manda M_PING cada segundo para que no lo den por perdido.
constexpr DWORD REMOTE_TIMEOUT = 15000, HOST_TIMEOUT = 20000;
enum Role { NONE, HOST, JOINER } g_role;
SOCKET g_sock = INVALID_SOCKET;
// Steam (src/steam.h, el mismo de CoD1): cada amigo es una direccion falsa 0.83.84.n:480 en el resto del mod
uint64_t g_steamPeer[steam::MAX_PEERS];

struct Remote {
    bool active;
    sockaddr_in addr;
} g_remote[MAX_CLIENTS];
lobby::List g_lobby;  // host: los que esperan en el menu y los que ya entraron, con su nombre (src/lobby.h)
bool g_lobbyDirty;    // host: mandar la lista ya (alguien entro o se fue)
DWORD g_joinedAt[MAX_CLIENTS];  // host: cuando entro cada remoto
int g_squadHandle;              // animscripts/squadmanager::addPlayerToSquad (ver HostSquads)
int g_squadRuns[MAX_CLIENTS];   // host: 1 si ya se corrio addPlayerToSquad sobre el remoto (HostSquads)
DWORD g_lastHeard[MAX_CLIENTS];  // host: ultimo paquete de cada remoto
DWORD g_hostHeard;               // joiner: ultimo paquete del host
DWORD g_levelStart;              // host: G_InitGame (nivel nuevo o partida cargada)
bool g_downed[MAX_CLIENTS];      // host: caido esperando que lo levanten
float g_reviveTime[MAX_CLIENTS]; // host: segundos que un companero lleva levantandolo
// Caidos para la brujula (CompassFrame): el host los anota y se los manda a los demas mientras haya alguno (M_FALLEN)
struct { uint8_t mask; float pos[MAX_CLIENTS][2]; DWORD at; } g_fallen;
bool Fallen(int n) { return g_fallen.mask >> n & 1 && GetTickCount() - g_fallen.at < 500; }

sockaddr_in g_host;
bool g_joined;
bool g_staleLevel;  // joiner: el nivel local perdio sus DObj al entrar (no se corre hasta cargar otro)
DWORD g_lastLevelFrame;  // ultimo frame con nivel corriendo (Cod2_Snapshot)
DWORD g_mapLoadSince;  // joiner: cargando el mapa del host (no pide entrar hasta G_InitGame)
int g_slot;
DWORD g_lastJoinTry;

// host: ultimo bloque de comandos del jugador 0 (los comandos "a todos" van solo a el), repetido en 3 snapshots
uint8_t g_block[BLOCK_SIZE];
int g_blockSends;
// joiner: lo ultimo que llego
uint8_t g_rxSnap[SNAP_MAX], g_rxBlock[BLOCK_SIZE];
int g_rxSnapLen;
bool g_rxSnapNew, g_rxBlockNew;
int g_rxBlockSeq = -1;

bool OpenSocket(uint16_t port)
{
    if (g_sock != INVALID_SOCKET) return true;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) return false;
    u_long nb = 1;
    ioctlsocket(g_sock, FIONBIO, &nb);
    int big = 1 << 20;
    setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (const char*)&big, sizeof big);
    setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, (const char*)&big, sizeof big);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (bind(g_sock, (sockaddr*)&a, sizeof a) != 0) {
        Log("no se pudo abrir el puerto UDP %d (%d)", port, WSAGetLastError());
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
        return false;
    }
    return true;
}

struct Packet {
    uint8_t buf[SNAP_MAX + BLOCK_SIZE + 64];
    int len = 0;
    explicit Packet(uint8_t type)
    {
        Put(MAGIC);
        buf[len++] = type;
    }
    void Put(const void* p, int n)
    {
        memcpy(buf + len, p, n);
        len += n;
    }
    template <class T> void Put(const T& v) { Put(&v, sizeof v); }
    void Send(const sockaddr_in& to) const
    {
        static int biggest[256];  // registro: el mas grande de cada tipo (de a saltos de 512 bytes)
        uint8_t type = buf[sizeof MAGIC];
        if (len > biggest[type] + 512) biggest[type] = len, Log("red: paquete '%c' de %d bytes", type, len);
        if (steam::IsAddr(to)) steam::Send(steam::IdOf(g_steamPeer, to), buf, len);
        else sendto(g_sock, (const char*)buf, len, 0, (const sockaddr*)&to, sizeof to);
    }
};

bool SameAddr(const sockaddr_in& a, const sockaddr_in& b) { return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port; }

// ---------- lobby (src/lobby.h) ----------
// El host atiende M_JOIN tambien en el menu: anota al que pide y le contesta con la lista (M_LOBBY). Cuando el host
// ya tiene nivel, el reintento de M_JOIN de cada uno recibe M_REJOIN como siempre y entra solo.

// nombre propio para M_JOIN y la lista: el de Steam; sin Steam vacio ("Host" / "Player N" en pantalla)
void MyName(char out[lobby::NAME])
{
    char raw[64] = "";
    if (steam::up) steam::Latin1(steam::Name(steam::MyId()), raw, sizeof raw);
    lobby::CleanName(raw, out);
}

// M_JOIN = mapa + 0 + nombre + 0; el nombre puede faltar
const char* JoinName(const uint8_t* body, int len)
{
    if (len <= 0 || body[len - 1]) return "";
    const char* name = (const char*)body + strlen((const char*)body) + 1;
    return name < (const char*)body + len ? name : "";
}

// ventana Co-op: ui_coop2_lobby 1 muestra ui_coop2_player1..4 en lugar de los amigos de Steam
bool g_lobbyUi;
char g_lobbyShown[lobby::MAX_PLAYERS][lobby::NAME];
int g_lobbyShownCount, g_lobbySaid;
void ShowLobby(const char (*names)[lobby::NAME], int count)
{
    bool same = g_lobbyUi && count == g_lobbyShownCount;
    for (int i = 0; i < count && same; ++i) same = !strcmp(names[i], g_lobbyShown[i]);
    if (same) return;
    char cmd[512];
    int at = snprintf(cmd, sizeof cmd, "set ui_coop2_lobby 1\n");
    for (int i = 0; i < lobby::MAX_PLAYERS; ++i)
        at += snprintf(cmd + at, sizeof cmd - at, "set ui_coop2_player%d \"%s\"\n", i + 1, i < count ? names[i] : "");
    Cbuf_AddText(cmd);
    memcpy(g_lobbyShown, names, count * sizeof names[0]);
    g_lobbyShownCount = count;
    g_lobbyUi = true;
}
void ClearLobbyUi()
{
    g_lobbySaid = 0;
    if (!g_lobbyUi) return;
    Cbuf_AddText("set ui_coop2_lobby 0\nset ui_coop2_player1 \"\"\nset ui_coop2_player2 \"\"\n"
                 "set ui_coop2_player3 \"\"\nset ui_coop2_player4 \"\"\n");
    g_lobbyUi = false;
}

// host en el menu: M_JOIN entra al lobby (lleno: M_FULL)
void HostLobbyJoin(const sockaddr_in& from, const uint8_t* body, int len)
{
    if (!g_lobby.Touch(from, JoinName(body, len), GetTickCount())) {
        Packet(M_FULL).Send(from);
        return;
    }
    g_lobbyDirty = true;
}

// host, cada 1 s (o ya si cambio algo): vence a los que no dan noticias (5 s en el menu; 60 s con nivel, porque
// mientras cargan la mision no mandan nada) y manda la lista a todos
void HostLobbyTick()
{
    static DWORD last;
    DWORD now = GetTickCount();
    if (!g_lobbyDirty && now - last < 1000) return;
    last = now;
    g_lobbyDirty = false;
    bool level = *LevelMap();
    for (int n = 1; n < MAX_CLIENTS && level; ++n)  // en el menu un remoto "activo" es uno que quedo del nivel anterior
        if (g_remote[n].active) g_lobby.Touch(g_remote[n].addr, nullptr, now);
    g_lobby.Expire(now, level ? 60000 : 5000);
    char names[lobby::MAX_PLAYERS][lobby::NAME], mine[lobby::NAME];
    MyName(mine);
    lobby::Display(mine, 0, names[0]);
    for (int i = 0; i < g_lobby.n; ++i) lobby::Display(g_lobby.e[i].name, i + 1, names[i + 1]);
    int count = 1 + g_lobby.n;
    uint8_t body[1 + lobby::MAX_PLAYERS * lobby::NAME];
    int len = lobby::Pack(body, sizeof body, names, count);
    for (int i = 0; i < g_lobby.n && len > 0; ++i) {
        Packet p(lobby::M_LOBBY);
        p.Put(body, len);
        p.Send(g_lobby.e[i].addr);
    }
    ShowLobby(names, count);
    if (count != g_lobbySaid) Log("lobby: %d jugadores", count), g_lobbySaid = count;
}

// el que se une: la lista del host
void JoinerLobby(const uint8_t* body, int len)
{
    char names[lobby::MAX_PLAYERS][lobby::NAME];
    int count = lobby::Unpack(body, len, names);
    if (count < 1) return;
    ShowLobby(names, count);
    if (count == g_lobbySaid) return;
    g_lobbySaid = count;
    Log("lobby: el host dice %d jugadores", count);
    if (!g_joined && !g_mapLoadSince) Status("In the lobby (%d players). Waiting for the host to start a mission.", count);
}

// ---------- DObj y animaciones ----------
// El juego arma el DObj de cada entidad (G_DObjUpdate 0x4d6110) en la tabla que dibuja el cliente: 0x74a980[entidad]
// = indice en el pool de DObj (0x74c200, 100 bytes). En el que se une su juego esta congelado, asi que el host le
// manda la forma de cada DObj visible (indices de la tabla de modelos 0x1b15ad0, que coincide en los dos con el mismo
// mapa, y el XAnim del arbol, que queda en la misma direccion) y el estado de cada nodo de animacion.
// DObj: +0 arbol, +0x18 cantidad de modelos, +0x1a sin colision (bits), +0x1c modelos, +0x3c padres.
// Arbol: +0 XAnim (+4 cantidad de nodos), +4 entidad+1, +8 u16 por nodo = indice en el pool de infos (0xa0a200, 0x28).
// Info: +0xc..+0x27 hora, hora anterior, vueltas, tiempo de mezcla, peso objetivo, peso, velocidad.
constexpr uintptr_t DOBJ_INDEX = 0x74a980, DOBJ_POOL = 0x74c200, G_MODELS = 0x1b15ad0, XANIM_INFOS = 0xa0a200;
// MAX_ENTS: las del SP (G_Spawn 0x4d7a40 llega a 0x7fe). Con 1024 el vehiculo de decoytown (entidad 1098) no le llegaba
// al que se une, que no lo veia (issue #28)
constexpr int DOBJ_SIZE = 100, INFO_SIZE = 0x28, INFO_STATE = 0xc, INFO_STATE_SIZE = 0x1c, MAX_ENTS = 2048, MAX_MODELS_PER = 8;
constexpr uintptr_t CL_DOBJ_CREATE = 0x42f630;     // cdecl (modelos {XModel*, tag, sin colision}[], cantidad, arbol), EAX = entidad
constexpr uintptr_t CL_DOBJ_FREE = 0x42f760;       // ECX = entidad
constexpr uintptr_t XANIM_ALLOC_INFO = 0x478830;   // ESI = arbol, cdecl (nodo) -> info
enum : uint8_t { M_DOBJ = 'D', M_ANIM = 'N', M_ENTS = 'E', M_MODELS = 'M', M_HINTS = 'H', M_MYMODELS = 'Y', M_SOUNDS = 'U',
                 M_FALLEN = 'W' };

uint8_t* ClientDObj(int e)
{
    uint16_t idx = *(uint16_t*)(DOBJ_INDEX + e * 2);
    return idx ? (uint8_t*)DOBJ_POOL + idx * DOBJ_SIZE : nullptr;
}

const char* LevelModelName(int i);
int ModelIndex(void* model)
{
    for (int i = 1; i < 256; ++i)
        if (((void**)G_MODELS)[i] == model && *LevelModelName(i)) return i;
    return -1;
}

uint32_t g_dobjSig[MAX_CLIENTS][MAX_ENTS];
DWORD g_dobjSent[MAX_CLIENTS][MAX_ENTS];

// Los DObj van con el numero de modelo del host. El que se une carga el mismo mapa, pero su tabla de modelos puede
// quedar en otro orden (otra version de los archivos del juego, algun mod): con los numeros corridos armaba soldados
// con modelos ajenos y el juego cortaba con "dobj for xmodel ... has more than 127 bones" (issue #19). El host manda
// los nombres de su tabla (M_MODELS) y el que se une usa el modelo suyo con ese nombre.
void* g_hostModel[256];      // joiner: el modelo de aca para cada numero del host (nullptr: no lo tiene)
bool g_hostModelSeen[256];   // joiner: ese numero ya llego en M_MODELS
DWORD g_modelsSent[MAX_CLIENTS];

uint32_t DObjSig(const uint8_t* d)
{
    uint32_t h = 2166136261u;
    auto mix = [&](const void* p, int len) {
        for (int i = 0; i < len; ++i) h = (h ^ ((const uint8_t*)p)[i]) * 16777619u;
    };
    uint8_t* tree = *(uint8_t**)d;
    void* xanim = tree ? *(void**)tree : nullptr;
    mix(d + 0x18, 1);
    mix(d + 0x1a, 1);
    mix(d + 0x1c, 4 * MAX_MODELS_PER);
    mix(d + 0x3c, MAX_MODELS_PER);
    mix(&xanim, 4);
    return h ? h : 1;
}

// XAnim de cada animtree cargado (scrAnimPub.xanim_lookup [2][128], ver 0x46e56d; +4 cantidad de nodos; el nombre en
// +0 queda en 0 en este exe). Su lugar en la tabla sale del orden en que el nivel carga sus scripts: es el mismo en
// cualquier PC con el mismo mapa, la direccion no (otro idioma, la version de Steam, otra configuracion).
constexpr uintptr_t XANIM_LOOKUP = 0x82d4dc;
constexpr int XANIM_SLOTS = 256, NO_SLOT = 0xffff;
int XAnimSlot(const uint8_t* xanim)
{
    for (int i = 0; xanim && i < XANIM_SLOTS; ++i)
        if (((uint8_t**)XANIM_LOOKUP)[i] == xanim) return i;
    return NO_SLOT;
}

// Paquetes propios de a lo sumo ~1200 bytes, como M_ENTS (CoD1: 1400): por internet uno mas grande va partido en
// fragmentos de IP, y hay routers que los tiran. Los de modelos y animaciones llegaban a 16 KB: con los fragmentos
// perdidos el que se une se quedaba sin animaciones (soldados en pose de T, issue #13).
constexpr int MOD_PACKET = 1200;

// host, despues de armar el snapshot del jugador n (lista de entidades en 0x8224a4, cantidad en 0x8224a0)
void HostSendDObjs(int n)
{
    const int count = *(int*)0x8224a0;
    const int* list = (const int*)0x8224a4;
    DWORD now = GetTickCount();
    static Packet dp(M_DOBJ), ap(M_ANIM);
    dp = Packet(M_DOBJ);
    ap = Packet(M_ANIM);
    auto flush = [&](Packet& p, uint8_t type) {
        if (p.len > 5) p.Send(g_remote[n].addr);
        p = Packet(type);
    };
    for (int i = 0; i < count; ++i) {
        int e = list[i];
        if (e < 0 || e >= MAX_ENTS) continue;
        uint8_t* d = ClientDObj(e);
        uint32_t sig = d ? DObjSig(d) : 0;
        if (sig != g_dobjSig[n][e] || (sig && now - g_dobjSent[n][e] > 2000)) {
            int nm = d ? d[0x18] : 0;
            if (nm > MAX_MODELS_PER) nm = MAX_MODELS_PER;
            uint8_t idx[MAX_MODELS_PER];
            bool ok = true;
            for (int k = 0; k < nm && ok; ++k) {
                int m = ModelIndex(*(void**)(d + 0x1c + k * 4));
                ok = m > 0;
                idx[k] = (uint8_t)m;
            }
            if (ok) {
                if (dp.len + 12 + 64 + 2 * MAX_MODELS_PER > MOD_PACKET) flush(dp, M_DOBJ);
                uint8_t* tree = d ? *(uint8_t**)d : nullptr;
                uint8_t* xanim = tree ? *(uint8_t**)tree : nullptr;
                dp.Put<uint16_t>((uint16_t)e);
                dp.Put<uint8_t>((uint8_t)nm);
                dp.Put<uint8_t>(d ? d[0x1a] : 0);
                dp.Put(xanim);
                dp.Put<int>(xanim ? *(int*)(xanim + 4) : 0);
                dp.Put<uint16_t>((uint16_t)XAnimSlot(xanim));
                dp.Put(idx, nm);
                if (nm) dp.Put(d + 0x3c, nm);
                g_dobjSig[n][e] = sig;
                g_dobjSent[n][e] = now;
            }
        }
        uint8_t* tree = d ? *(uint8_t**)d : nullptr;
        if (!tree) continue;
        int size = *(int*)(*(uint8_t**)tree + 4);
        int used = 0;
        for (int a = 0; a < size; ++a) used += *(uint16_t*)(tree + 8 + a * 2) != 0;
        if (ap.len + 4 + used * (2 + INFO_STATE_SIZE) > MOD_PACKET) flush(ap, M_ANIM);
        ap.Put<uint16_t>((uint16_t)e);
        ap.Put<uint16_t>((uint16_t)used);
        for (int a = 0; a < size; ++a) {
            uint16_t info = *(uint16_t*)(tree + 8 + a * 2);
            if (!info) continue;
            ap.Put<uint16_t>((uint16_t)a);
            ap.Put((uint8_t*)XANIM_INFOS + info * INFO_SIZE + INFO_STATE, INFO_STATE_SIZE);
        }
    }
    flush(dp, M_DOBJ);
    flush(ap, M_ANIM);
}

bool g_ourFree;  // Cod2_KeepDObj deja borrar los cuerpos solo desde aca
// El snapshot de CoD2 lleva solo los numeros de las entidades: el cliente copia el estado de cada una (los primeros
// 0xa0 bytes de la gentity, 0x4a4330) directo de la memoria del juego. En el que se une esa memoria es la de su juego
// congelado, asi que el host le manda el estado de las entidades de su snapshot: solo las palabras que cambiaron desde
// lo ultimo que le mando, y cada tanto una entera (por si se perdio un paquete).
constexpr int ES_WORDS = 0xa0 / 4, ENT_PACKET = 1200, REFRESH_PER_SNAP = 8;
uint32_t g_entSent[MAX_CLIENTS][MAX_ENTS][ES_WORDS];
bool g_entKnown[MAX_CLIENTS][MAX_ENTS];
int g_entRefresh[MAX_CLIENTS];

void HostSendEntities(int n)
{
    const int count = *(int*)0x8224a0;
    const int* list = (const int*)0x8224a4;
    static Packet ep(M_ENTS);
    ep = Packet(M_ENTS);
    int refresh = count ? g_entRefresh[n] % count : 0, refreshed = 0;
    for (int i = 0; i < count; ++i) {
        int e = list[i];
        if (e < 0 || e >= MAX_ENTS) continue;
        const uint32_t* now = (const uint32_t*)Entity(e);
        uint32_t* sent = g_entSent[n][e];
        bool full = !g_entKnown[n][e] || (refreshed < REFRESH_PER_SNAP && i >= refresh && ++refreshed);
        uint8_t mask[5] = {};
        int words = 0;
        for (int w = 0; w < ES_WORDS; ++w)
            if (full || now[w] != sent[w]) mask[w >> 3] |= 1 << (w & 7), ++words;
        if (!words) continue;
        if (ep.len + 7 + words * 4 > ENT_PACKET) {
            ep.Send(g_remote[n].addr);
            ep = Packet(M_ENTS);
        }
        ep.Put<uint16_t>((uint16_t)e);
        ep.Put(mask, 5);
        for (int w = 0; w < ES_WORDS; ++w)
            if (mask[w >> 3] & (1 << (w & 7))) ep.Put(now[w]), sent[w] = now[w];
        g_entKnown[n][e] = true;
    }
    if (ep.len > 5) ep.Send(g_remote[n].addr);
    g_entRefresh[n] = refresh + REFRESH_PER_SNAP;
}

// joiner: se escribe en sus gentities (su juego no corre); el cliente lo copia al procesar el snapshot
void JoinerApplyEntities(const uint8_t* p, int len)
{
    const uint8_t* end = p + len;
    while (p + 7 <= end) {
        int e = *(const uint16_t*)p;
        const uint8_t* mask = p + 2;
        p += 7;
        if (e >= MAX_ENTS) return;
        uint32_t* st = (uint32_t*)Entity(e);
        for (int w = 0; w < ES_WORDS; ++w) {
            if (!(mask[w >> 3] & (1 << (w & 7)))) continue;
            if (p + 4 > end) return;
            st[w] = *(const uint32_t*)p;
            p += 4;
        }
    }
}

// Los arboles de las entidades del juego (ent+0x1f4) salen de la memoria de los scripts (XAnimCreateTree 0x42f280 pide
// 5 * nodos + 9 bytes a MT_AllocIndex). Se sueltan como G_FreeEntity (0x4d7d41..0x4d7d77): XAnimClearTree 0x478db0
// (arbol, 0), XAnimFreeTree 0x478e10 (arbol) y MT_Free 0x45ee80 (arbol, tamano).
constexpr int GE_TREE = 0x1f4;
uint8_t* g_ownTree[MAX_ENTS];
void FreeTree(uint8_t* tree)
{
    int size = *(int*)(*(uint8_t**)tree + 4) * 5 + 9;
    ((void(__cdecl*)(uint8_t*, int))0x478db0)(tree, 0);
    ((void(__cdecl*)(uint8_t*))0x478e10)(tree);
    ((void(__cdecl*)(uint8_t*, int))0x45ee80)(tree, size);
}

// Los arboles armados aca (cuerpos en el host, DObj copiados del host en el que se une) van al heap y no a la memoria
// de los scripts: XAnimCreateTree 0x42f280 solo pide 5 * nodos + 9 bytes en cero con el XAnim al principio, y los
// soldados del juego tampoco usan esa memoria para sus arboles. Con ~50 soldados copiados (5 KB cada uno) el que se
// une llegaba al 80% de esa memoria en decoytown y se quedaba sin ella en niveles grandes (hill400_defend).
uint8_t* CreateTree(uint8_t* xanim)
{
    uint8_t* tree = (uint8_t*)calloc(1, *(int*)(xanim + 4) * 5 + 9);
    if (tree) *(uint8_t**)tree = xanim;
    return tree;
}

void FreeOwnTree(uint8_t* tree)
{
    ((void(__cdecl*)(uint8_t*, int))0x478db0)(tree, 0);
    ((void(__cdecl*)(uint8_t*))0x478e10)(tree);
    free(tree);
}

void FreeClientDObj(int e)
{
    uint8_t* d = ClientDObj(e);
    uint8_t* tree = d ? *(uint8_t**)d : nullptr;
    if (tree && tree == g_ownTree[e]) FreeOwnTree(tree);
    g_ownTree[e] = nullptr;
    int ent = e;
    g_ourFree = true;
    asm volatile("call *%1" : "+c"(ent) : "r"(CL_DOBJ_FREE) : "eax", "edx", "memory");
    g_ourFree = false;
}

__attribute__((noinline)) void CreateClientDObj(int e, const void* models, int count, uint8_t* tree)  // asm sin registros libres si se inlinea
{
    int ent = e;
    asm volatile("push %3\n\tpush %2\n\tpush %1\n\tcall *%4\n\tadd $12, %%esp"
                 : "+a"(ent)
                 : "r"(models), "r"(count), "r"(tree), "r"(CL_DOBJ_CREATE)
                 : "ecx", "edx", "memory");
}

// El XAnim va por su lugar en la tabla de animtrees (XAnimSlot) y, si no esta ahi, por direccion. Solo por direccion
// coincidia con los dos juegos en la misma PC: en otra, cada soldado quedaba sin arbol, en pose de T (issue #13).
void JoinerApplyDObjs(const uint8_t* p, int len)
{
    const uint8_t* end = p + len;
    while (p + 14 <= end) {
        int e = *(const uint16_t*)p, nm = p[2], noCollide = p[3];
        uint8_t* hostXAnim = *(uint8_t* const*)(p + 4);
        int size = *(const int*)(p + 8), slot = *(const uint16_t*)(p + 12);
        p += 14;
        if (e >= MAX_ENTS || nm > MAX_MODELS_PER || p + nm * 2 > end) return;
        const uint8_t *idx = p, *parents = p + nm;
        p += nm * 2;
        if (!nm) {
            if (ClientDObj(e)) FreeClientDObj(e);
            continue;
        }
        uint8_t* xanim = slot < XANIM_SLOTS ? ((uint8_t**)XANIM_LOOKUP)[slot] : hostXAnim;
        static int told;
        if (hostXAnim && told < 4) ++told, Log("joiner: animtree del host en el lugar %d (%p alla, %p aca)", slot, hostXAnim, xanim);
        if (xanim && (IsBadReadPtr(xanim, 8) || *(int*)(xanim + 4) != size)) {
            static int warned;
            if (warned++ < 5)
                Log("joiner: el animtree del host (lugar %d, %p, %d nodos) no esta aca (entidad %d)", slot, (void*)hostXAnim,
                    size, e);
            xanim = nullptr;
        }
        struct { void* model; const char* tag; int noCollide; } models[MAX_MODELS_PER];
        bool seen = true, have = true;
        for (int k = 0; k < nm; ++k) {
            models[k] = {g_hostModel[idx[k]], nullptr, (noCollide >> k) & 1};
            seen = seen && g_hostModelSeen[idx[k]];
            have = have && models[k].model;
        }
        if (!seen || !have) continue;  // la tabla del host no llego (el DObj vuelve en 2 s) o el modelo no esta aca
        uint8_t* d = ClientDObj(e);
        bool same = d && d[0x18] == nm && (*(uint8_t**)d ? **(uint8_t***)d : nullptr) == xanim;
        for (int k = 0; same && k < nm; ++k) same = *(void**)(d + 0x1c + k * 4) == models[k].model;
        if (!same) {
            if (d) FreeClientDObj(e);
            uint8_t* tree = xanim ? CreateTree(xanim) : nullptr;
            CreateClientDObj(e, models, nm, tree);
            d = ClientDObj(e);
            if (tree && !d) FreeOwnTree(tree);
            g_ownTree[e] = d ? tree : nullptr;
            static int created;
            if (created++ < 20) Log("joiner: DObj %d con %d modelos (arbol %p)", e, nm, (void*)tree);
            if (!d) continue;
        }
        memcpy(d + 0x3c, parents, nm);
    }
}

void JoinerApplyAnims(const uint8_t* p, int len)
{
    const uint8_t* end = p + len;
    static uint8_t seen[4096];
    while (p + 4 <= end) {
        int e = *(const uint16_t*)p, count = *(const uint16_t*)(p + 2);
        p += 4;
        if (p + count * (2 + INFO_STATE_SIZE) > end || e >= MAX_ENTS) return;
        uint8_t* d = ClientDObj(e);
        uint8_t* tree = d ? *(uint8_t**)d : nullptr;
        int size = tree ? *(int*)(*(uint8_t**)tree + 4) : 0;
        if (size > (int)sizeof seen) size = 0;
        memset(seen, 0, size);
        for (int k = 0; k < count; ++k, p += 2 + INFO_STATE_SIZE) {
            int a = *(const uint16_t*)p;
            if (a >= size) continue;
            seen[a] = 1;
            uint16_t* slot = (uint16_t*)(tree + 8 + a * 2);
            if (!*slot) {  // como XAnimSetGoalWeight (0x478f10) cuando el nodo no tenia info
                int node = a;
                uint8_t* t = tree;
                uint8_t* info;
                asm volatile("push %2\n\tcall *%3\n\tadd $4, %%esp" : "=a"(info), "+S"(t) : "r"(node), "r"(XANIM_ALLOC_INFO)
                             : "ecx", "edx", "memory");
                if (!info) continue;
                memset(info + 0xc, 0, 0x1c);
                *(uint16_t*)(info + 2) = 0xffff;
                *(uint16_t*)info = *(uint16_t*)(info + 4) = *(uint16_t*)(info + 6) = 0;
            }
            memcpy((uint8_t*)XANIM_INFOS + *slot * INFO_SIZE + INFO_STATE, p + 2, INFO_STATE_SIZE);
        }
        for (int a = 0; a < size; ++a) {  // lo que el host ya no tiene queda sin peso
            uint16_t info = *(uint16_t*)(tree + 8 + a * 2);
            if (info && !seen[a]) memset((uint8_t*)XANIM_INFOS + info * INFO_SIZE + 0x1c, 0, 8);
        }
    }
}

// ---------- cuerpos de los jugadores (en el SP el jugador no tiene modelo) ----------
// Con algun remoto, el host le arma a cada jugador un DObj de soldado (cuerpo, cabeza y casco de algun soldado aliado
// del nivel, con el XAnim de los humanos) y lo anima segun como se mueve. Mientras se arman los snapshots la entidad
// del jugador pasa a "general" (eType 0, sin cabeceo): el cliente dibuja su DObj; despues vuelve a ser jugador.
// XAnim: nodo i en +0xc + i*8 {u16 hijos, u16 padre, ..., XAnimParts* si es hoja}; XAnimParts +8 frecuencia
// (vueltas por segundo), +0x24 nombre.
constexpr int PS_CLIENTNUM = 0xa8;
constexpr int PS_PMFLAGS = 0xc, PS_ORIGIN = 0x14, PS_VELOCITY = 0x20, PS_YAW = 0xc8, ES_PITCH = 0x44, ES_ROLL = 0x4c;
enum BodyAnim {
    BA_IDLE, BA_WALK, BA_RUN, BA_BACK, BA_LEFT, BA_RIGHT, BA_DOWNED,
    BA_CROUCH, BA_CROUCH_FWD, BA_CROUCH_BACK, BA_CROUCH_LEFT, BA_CROUCH_RIGHT, BA_PRONE, BA_PRONE_CRAWL, BA_COUNT
};
const char* const kBodyAnimName[BA_COUNT] = {
    "stand_aim_straight", "stand_walk_combat_loop_01", "combatrun_forward_1", "combatrun_back", "combatrun_left",
    "combatrun_right",    "wounded_crawlidle",         "crouch_aim_straight", "crouchwalk_loop", "crouchrun_loop_back",
    "crouchrun_loop_left", "crouchrun_loop_right",     "prone_aim_idle",      "prone_crawl"};
constexpr int PMF_PRONE = 0x1, PMF_DUCKED = 0x2;
uint8_t* g_bodyTree[MAX_CLIENTS];
int g_bodyAnim[MAX_CLIENTS] = {-1, -1, -1, -1};
uint8_t* g_humanXAnim;
int g_animIndex[BA_COUNT];

uint8_t* XAnimNode(uint8_t* xanim, int i) { return xanim + 0xc + i * 8; }
uint8_t* XAnimLeafParts(uint8_t* xanim, int i)
{
    uint8_t* node = XAnimNode(xanim, i);
    return *(uint16_t*)node ? nullptr : *(uint8_t**)(node + 4);
}

int AnimIndex(uint8_t* xanim, const char* name)
{
    int size = *(int*)(xanim + 4);
    for (int i = 0; i < size; ++i) {
        uint8_t* parts = XAnimLeafParts(xanim, i);
        const char* n = parts && !IsBadReadPtr(parts, 0x28) ? *(const char**)(parts + 0x24) : nullptr;
        if (n && !IsBadReadPtr(n, 1) && !_stricmp(n, name)) return i;
    }
    return -1;
}

const char* ModelName(void* model) { return model ? *(const char**)((uint8_t*)model + 0x88) : ""; }

// Arma enganchada a una entidad (ent+0x1d4 indices de modelo, ent+0x1dc el tag de cada uno como string del juego,
// como los arma G_DObjUpdate 0x4d6110): el primer modelo "weapon_*" y su tag.
constexpr uintptr_t SL_STRINGS = 0x8aed00;  // base de los strings del script; el string i esta en base + 4 + i * 8
bool EntityWeapon(int e, void** model, const char** tag)
{
    uint8_t* ent = Entity(e);
    for (int j = 0; j < 7; ++j) {
        int m = ent[0x1d4 + j], t = *(uint16_t*)(ent + 0x1dc + j * 2);
        void* xm = m ? ((void**)G_MODELS)[m] : nullptr;
        if (!xm || !t || _strnicmp(ModelName(xm), "weapon_", 7)) continue;
        *model = xm;
        *tag = (const char*)(*(uintptr_t*)SL_STRINGS + 4 + t * 8);
        return true;
    }
    return false;
}

// Nombre del modelo i del nivel (sin "xmodel/"), "" si el lugar esta libre. G_MODELS no se limpia al cambiar de nivel:
// los lugares que el nivel nuevo no usa siguen apuntando a modelos del anterior, ya liberados, y leer su nombre cerraba
// el host al mandar la tabla a un remoto en el segundo mapa (issue #24). El configstring del modelo (u16 en 0x81545a +
// i*2, string del script) si se vacia: es lo que mira G_ModelIndex.
constexpr uintptr_t MODEL_CONFIGSTRINGS = 0x81545a;
const char* LevelModelName(int i)
{
    uint16_t s = *(const uint16_t*)(MODEL_CONFIGSTRINGS + i * 2);
    const char* name = s ? (const char*)(*(uintptr_t*)SL_STRINGS + 4 + s * 8) : "";
    return _strnicmp(name, "xmodel/", 7) ? "" : name + 7;
}

void* LevelModel(const char* name)  // modelo del nivel por nombre (sin "xmodel/")
{
    if (!*name) return nullptr;
    for (int i = 1; i < 256; ++i)
        if (!_stricmp(LevelModelName(i), name)) return ((void**)G_MODELS)[i];
    return nullptr;
}

// Textos de ayuda ("Press F to repair cable"): configstrings 0x4cd..0x4ec que setHintString (0x4f0da0) llena a
// medida que los scripts del host los usan. El que se une los lee de su propio servidor (el cliente apunta a
// sv.configstrings, 0x815420) y su nivel no corre esos scripts: veia el icono de usar sin el texto (issue #22). El host
// manda los suyos con la tabla de modelos y el que se une los copia con SV_SetConfigstring (0x448b80).
// Lo mismo los alias de sonido (configstrings 0x11d..0x21c, G_FindConfigstringIndex desde playLoopSound 0x4ef489): el
// cliente busca por nombre el del numero que trae la entidad (0x4ac8f3) y despues de cargar un punto de control el
// host los tiene en otro orden que el que se une. Con la MG42 en manos de la IA el que se une cortaba con "tried to
// blend between sound aliases 'weap_mg42_loop' and 'weap_mg42_loop_plr'" y no oia la MG ni la flak (issue #28).
constexpr int CS_HINTS = 0x4cd, MAX_HINTS = 32, CS_SOUNDS = 0x11d, MAX_SOUNDS = 256;
constexpr uintptr_t SV_SET_CONFIGSTRING = 0x448b80;
const char* ConfigString(int index)
{
    uint16_t s = *(const uint16_t*)(0x815420 + index * 2);
    return s ? (const char*)(*(uintptr_t*)SL_STRINGS + 4 + s * 8) : "";
}

void HostSendConfigs(int n, uint8_t type, int base, int count)
{
    Packet p(type);
    for (int i = 0; i < count; ++i) {
        const char* text = ConfigString(base + i);
        int l = (int)strnlen(text, 255);
        if (!l) continue;
        if (p.len + 2 + l > MOD_PACKET) p.Send(g_remote[n].addr), p = Packet(type);
        p.Put<uint8_t>((uint8_t)i);
        p.Put(text, l);
        p.Put<uint8_t>(0);
    }
    if (p.len > 5) p.Send(g_remote[n].addr);
}
void HostSendHints(int n)
{
    HostSendConfigs(n, M_HINTS, CS_HINTS, MAX_HINTS);
    HostSendConfigs(n, M_SOUNDS, CS_SOUNDS, MAX_SOUNDS);
}

// La copia del cliente (cl.gameState, 0x6204f0, numeros de SL como sv.configstrings): es la que lee el cgame para los
// sonidos de una entidad (0x4ac8c4) y solo cambia con los "cs" del servidor (0x401540), que al que se une no le llegan
// (recibe los comandos del host). Seguia con los nombres de su nivel: con el camion de decoytown en marcha (motor 15 y
// 16 en el host) mezclaba weap_mg42_cooldown con weap_mg42_cooldown_plr, los suyos 15 y 16, y cortaba (issue #28).
// Como 0x401540: suelta el string viejo (0x463490, largo de 0x462910) y toma uno nuevo (0x462cf0).
constexpr uintptr_t CL_CONFIGSTRINGS = 0x6204f0;
const char* ClientConfigString(int index)
{
    uint16_t s = *(const uint16_t*)(CL_CONFIGSTRINGS + index * 2);
    return s ? (const char*)(*(uintptr_t*)SL_STRINGS + 4 + s * 8) : "";
}
void ClientSetConfigString(int index, const char* text)
{
    uint16_t* slot = (uint16_t*)(CL_CONFIGSTRINGS + index * 2);
    if (*slot) {
        uintptr_t entry = *(uintptr_t*)SL_STRINGS + *slot * 8;
        int len;
        asm volatile("call *%2" : "=a"(len), "+c"(entry) : "r"((uintptr_t)0x462910) : "edx", "memory");
        ((void(__cdecl*)(int, int))0x463490)(*slot, len + 1);
    }
    *slot = (uint16_t)((int(__cdecl*)(const char*, int, int, int))0x462cf0)(text, 0, (int)strlen(text) + 1, 0x12);
}

void JoinerApplyConfigs(const uint8_t* p, int len, int base, int count, const char* what)
{
    // sin nivel corriendo (error del juego, carga) el servidor local no tiene configstrings: SV_SetConfigstring se
    // cerraba en 0x448be9 (issue #28)
    if (!*LevelMap()) return;
    const uint8_t* end = p + len;
    while (p + 2 <= end) {
        int i = *p++;
        const uint8_t* z = (const uint8_t*)memchr(p, 0, end - p);
        if (!z || i >= count) return;
        if (strcmp(ConfigString(base + i), (const char*)p)) {
            Log("joiner: %s %d del host: %s (aca: %s)", what, i, (const char*)p, ConfigString(base + i));
            ((void(__cdecl*)(int, const char*))SV_SET_CONFIGSTRING)(base + i, (const char*)p);
        }
        if (strcmp(ClientConfigString(base + i), (const char*)p)) {
            Log("joiner: %s %d del host en el cliente: %s (estaba: %s)", what, i, (const char*)p, ClientConfigString(base + i));
            ClientSetConfigString(base + i, (const char*)p);
        }
        p = z + 1;
    }
}

// host: su tabla de modelos (numero y nombre, ver g_hostModel) al jugador n al entrar y cada 2 s por si se pierde
void HostSendModels(int n)
{
    DWORD now = GetTickCount();
    if (g_modelsSent[n] && now - g_modelsSent[n] < 2000) return;
    g_modelsSent[n] = now;
    static Packet p(M_MODELS);
    p = Packet(M_MODELS);
    for (int i = 1; i < 256; ++i) {
        const char* name = LevelModelName(i);
        int l = (int)strnlen(name, 63);
        if (!l) continue;
        if (p.len + 2 + l > MOD_PACKET) p.Send(g_remote[n].addr), p = Packet(M_MODELS);
        p.Put<uint8_t>((uint8_t)i);
        p.Put(name, l);
        p.Put<uint8_t>(0);
    }
    if (p.len > 5) p.Send(g_remote[n].addr);
    HostSendHints(n);
}

// Al reves: la tabla de modelos del que se une (numero y nombre) al host. El playerState lleva en +0xc0 el modelo de
// las manos en primera persona (setViewModel, 0x538bb0: G_ModelIndex). El host le copia el suyo al remoto y el cliente
// del que se une lo busca en su propia tabla: despues de pasar de nivel o de un punto de control las tablas no tienen
// el mismo orden y el que se une veia otro modelo como manos, con el arma deformada (issue #26). El host lo traduce
// por nombre al armar el snapshot de ese jugador (ver HostSendSnapshots).
constexpr int PS_VIEWMODEL = 0xc0;
char g_remoteModel[MAX_CLIENTS][256][48];  // host: tabla de modelos de cada remoto
DWORD g_myModelsSent;                       // joiner: 0 = mandarla ya (recien aceptado)
void JoinerSendModels()
{
    if (g_myModelsSent && GetTickCount() - g_myModelsSent < 5000) return;
    g_myModelsSent = GetTickCount();
    Packet p(M_MYMODELS);
    for (int i = 1; i < 256; ++i) {
        const char* name = LevelModelName(i);
        int l = (int)strnlen(name, 47);
        if (!l) continue;
        if (p.len + 2 + l > MOD_PACKET) p.Send(g_host), p = Packet(M_MYMODELS);
        p.Put<uint8_t>((uint8_t)i);
        p.Put(name, l);
        p.Put<uint8_t>(0);
    }
    if (p.len > 5) p.Send(g_host);
}

void HostRemoteModels(int n, const uint8_t* p, int len)
{
    const uint8_t* end = p + len;
    while (p + 2 <= end) {
        int i = *p++;
        const uint8_t* z = (const uint8_t*)memchr(p, 0, end - p);
        if (!z) return;
        snprintf(g_remoteModel[n][i], sizeof g_remoteModel[n][i], "%s", (const char*)p);
        p = z + 1;
    }
}

int RemoteModelIndex(int n, int hostIndex)  // -1: el remoto no mando su tabla o no tiene ese modelo
{
    const char* name = hostIndex > 0 && hostIndex < 256 ? LevelModelName(hostIndex) : "";
    if (!*name) return -1;
    if (!_stricmp(g_remoteModel[n][hostIndex], name)) return hostIndex;
    for (int i = 1; i < 256; ++i)
        if (!_stricmp(g_remoteModel[n][i], name)) return i;
    return -1;
}

void JoinerApplyModels(const uint8_t* p, int len)
{
    const uint8_t* end = p + len;
    while (p + 2 <= end) {
        int i = *p++;
        const uint8_t* z = (const uint8_t*)memchr(p, 0, end - p);
        if (!z) return;
        void* m = LevelModel((const char*)p);
        if (!g_hostModelSeen[i] && !m) Log("joiner: el modelo %d del host (%s) no esta aca", i, (const char*)p);
        g_hostModel[i] = m;
        g_hostModelSeen[i] = true;
        p = z + 1;
    }
}

// En los niveles sin soldados aliados (libya, los de tanques) no hay de donde copiar un cuerpo aliado: al terminar la
// precarga del nivel (0x4da470 corre el primer frame con level.initializing 0x1c60528 en 1) se precargan cuerpo, cabeza
// y casco de la campana del mapa, como la elige maps\_loadout.gsc. Pasa igual en el host y en el que se une (mismo mapa,
// misma precarga), asi que quedan con el mismo indice de modelo en los dos.
// G_ModelIndex (0x4d59f0, EDI = "xmodel/...") corta el juego si no hay lugar: el modelo i esta libre si su configstring
// (u16 en 0x81545a + i*2, string del script) es "".
constexpr uintptr_t G_MODEL_INDEX = 0x4d59f0, PRECACHE_END = 0x4da52c;
constexpr uintptr_t SHUTDOWN_GAME_CALL = 0x4489b1;  // SV_ShutdownGameProgs (0x4489a0) -> G_ShutdownGame (0x4d9ce0)
const char* const* CampaignBody()
{
    static const char* const russian[] = {"xmodel/character_russian_trench_b", "xmodel/head_russian_winter_jon",
                                          "xmodel/helmet_russian_padded_b"};
    static const char* const africa[] = {"xmodel/character_british_afrca_body", "xmodel/head_british_paul",
                                         "xmodel/helmet_british_afrca"};
    static const char* const normandy[] = {"xmodel/character_british_normandy_a", "xmodel/head_british_paul",
                                           "xmodel/helmet_british_normandy_a"};
    static const char* const american[] = {"xmodel/character_us_ranger_pvt_a", "xmodel/head_us_ranger_david",
                                           "xmodel/helmet_us_ranger_generic"};
    const char* map = MapName();
    for (const char* m : {"moscow", "trainyard", "downtown_sniper", "downtown_assault", "cityhall", "tankhunt", "demolition"})
        if (!_stricmp(map, m)) return russian;
    for (const char* m : {"decoytrenches", "decoytown", "elalamein", "eldaba", "libya", "88ridge", "toujane",
                          "toujane_ride", "matmata"})
        if (!_stricmp(map, m)) return africa;
    for (const char* m : {"beltot", "crossroads", "newvillers", "breakout"})
        if (!_stricmp(map, m)) return normandy;
    return american;
}

extern "C" void __cdecl Cod2_PrecacheEnd()
{
    int firstFree = 1;
    uintptr_t base = *(uintptr_t*)SL_STRINGS;
    for (; firstFree < 256; ++firstFree) {
        uint16_t s = *(uint16_t*)(MODEL_CONFIGSTRINGS + firstFree * 2);
        if (!s || !*(const char*)(base + 4 + s * 8)) break;
    }
    const char* const* names = CampaignBody();
    if (firstFree + 3 > 256) {
        Log("precarga: sin lugar para el cuerpo aliado (%d modelos)", firstFree - 1);
        return;
    }
    int idx[3];
    for (int k = 0; k < 3; ++k) {
        const char* name = names[k];
        asm volatile("call *%2" : "=a"(idx[k]), "+D"(name) : "r"(G_MODEL_INDEX) : "ecx", "edx", "memory");
    }
    Log("precarga: cuerpo aliado %s (modelos %d %d %d)", names[0] + 7, idx[0], idx[1], idx[2]);
}

// Partes de un soldado aliado del nivel (de algun DObj con el XAnim de los humanos): cuerpo, cabeza, casco/gorra y
// su arma. Primero uno con arma (los personajes con nombre no la tienen en el DObj). Si en el nivel no hay aliados, el
// precargado de la campana con el XAnim de cualquier humano.
int FindBodyModels(void** out, void** weapon, const char** tag)
{
    for (int pass = 0; pass < 3; ++pass)
        for (int e = MAX_CLIENTS; e < MAX_ENTS; ++e) {
            uint8_t* d = ClientDObj(e);
            uint8_t* tree = d ? *(uint8_t**)d : nullptr;
            if (!tree || *(int*)(*(uint8_t**)tree + 4) < 500 || d[0x18] < 2) continue;
            const char* body = ModelName(*(void**)(d + 0x1c));
            if (_strnicmp(body, "character_", 10)) continue;
            bool allied = strstr(body, "russian") || strstr(body, "british") || strstr(body, "american") || strstr(body, "us_");
            bool armed = EntityWeapon(e, weapon, tag);
            if ((pass == 0 && !(allied && armed)) || (pass == 1 && !allied)) continue;
            if (!armed) *weapon = nullptr;
            int count = 0;
            if (pass == 2) {
                const char* const* names = CampaignBody();
                while (count < 3 && (out[count] = LevelModel(names[count] + 7))) ++count;
                if (count < 3) count = 0;
            }
            for (int k = 0; k < d[0x18] && count < 3; ++k) {
                void* m = *(void**)(d + 0x1c + k * 4);
                const char* name = ModelName(m);
                // el arma del soldado copiado no es parte del cuerpo (la de la mano va aparte, en su tag): la medica de
                // trainyard trae "weapon_mosinnagant" de segundo modelo, sin tag, y quedaba tirado a los pies (issue #22)
                if (!_strnicmp(name, "weapon_", 7)) continue;
                if (k < 2 || !_strnicmp(name, "helmet", 6) || !_strnicmp(name, "gear_", 5)) out[count++] = m;
            }
            // la medica de tankhunt (character_russian_diana_medic) es un solo modelo sin cabeza aparte: quedaba en 1 parte
            // y no se armaba ningun cuerpo, no se veian (issue #22). Se sigue con otro soldado o con el de la campana.
            if (count < 2) continue;
            g_humanXAnim = *(uint8_t**)tree;
            return count;
        }
    return 0;
}

// El arma que el jugador tiene en la mano (playerState +0xb0): su definicion (0x1c64548[arma], como la usa
// ClientEndFrame) trae en +0x1b4 el nombre del modelo ("xmodel/weapon_svt40"), que se busca entre los modelos del
// nivel. Si no esta cargado queda el arma del soldado copiado.
constexpr uintptr_t WEAPON_DEFS = 0x1c64548;
constexpr int PS_WEAPON = 0xb0, WD_WORLD_MODEL = 0x1b4;

// Tabla de armas (cantidad en 0x1cbad9c, definiciones en 0x1c64548[1..], nombre en +0). Al pasar de nivel por el final
// de una mision el juego la conserva (el jugador sigue con sus armas) y suma al final las del nivel nuevo; al cargar el
// mapa de cero (lo que hace el que se une, o Reiniciar nivel) la vacia. Con los numeros de arma corridos el que se une
// veia otra arma en la mano, un arma tirada a sus pies y cortaba con "No XModel loaded for item index" (issues #22 y
// #23). El host manda sus armas en orden con M_REJOIN y el que se une las registra en G_InitGame apenas se prepara la
// tabla (0x531fb0, ver Cod2_InitWeapons), antes que las ametralladoras del mapa y las del nivel: G_FindItem 0x4fac00
// con level.initializing en 1, como las registra el juego. Despues el nivel encuentra las suyas ya registradas.
constexpr uintptr_t WEAPON_COUNT = 0x1cbad9c, LEVEL_INITIALIZING = 0x1c60528, G_FIND_ITEM = 0x4fac00, BG_ITEMLIST = 0x5a66f8;
constexpr uintptr_t INIT_WEAPONS = 0x531fb0;
constexpr int ITEM_SIZE = 0x2c, MAX_WEAPONS = 128;
char g_hostWeapons[MAX_WEAPONS][64];
int g_hostWeaponCount;

// M_REJOIN con el mapa que ya se cargo: normalmente es un aviso repetido y se ignora. Si trae otras armas que las de aca
// (el primero salio con la tabla del host a medio armar) hay que cargar de nuevo: ignorarlo dejaba entrar al remoto con
// los numeros de arma corridos, un thompson que era un panzerschreck automatico o el corte "No XModel loaded for item
// index" (issue #26). Una lista mas corta pero igual hasta ahi es el aviso viejo.
bool HostWeaponsDiffer(const uint8_t* body, int len)
{
    const char *q = (const char*)body, *end = q + len;
    q += strlen(q) + 1;  // despues del mapa
    for (int i = 1; q < end && *q; q += strlen(q) + 1, ++i) {
        const uint8_t* def = i <= *(int*)WEAPON_COUNT && i < MAX_WEAPONS ? ((const uint8_t**)WEAPON_DEFS)[i] : nullptr;
        if (_stricmp(def ? *(const char* const*)def : "", q)) return true;
    }
    return false;
}

void JoinerRegisterHostWeapons()
{
    int was = *(int*)LEVEL_INITIALIZING, ok = 0;
    *(int*)LEVEL_INITIALIZING = 1;
    for (int i = 0; i < g_hostWeaponCount; ++i) {
        const char* name = g_hostWeapons[i];
        uint8_t* item;
        asm volatile("call *%2" : "=a"(item) : "a"(name), "r"(G_FIND_ITEM) : "ecx", "edx", "memory");
        int index = item ? (int)(item - (uint8_t*)BG_ITEMLIST) / ITEM_SIZE : 0;
        if (index != i + 1) {
            Log("joiner: el arma %d del host (%s) quedo en %d aca", i + 1, name, index);
            break;
        }
        ++ok;
    }
    *(int*)LEVEL_INITIALIZING = was;
    Log("joiner: %d de %d armas del host registradas en su orden", ok, g_hostWeaponCount);
}

// G_InitGame -> 0x531fb0 (prepara la tabla de armas y registra las fijas y "defaultweapon"), desde 0x4d9994 o 0x4d9a22
extern "C" void __cdecl Cod2_InitWeapons()
{
    ((void(__cdecl*)())INIT_WEAPONS)();
    if (g_role == JOINER && g_hostWeaponCount) JoinerRegisterHostWeapons();
}
int g_bodyWeapon[MAX_CLIENTS];

void* PlayerWeaponModel(int n)
{
    int w = *(int*)(GClient(n) + PS_WEAPON);
    uint8_t* def = w > 0 && w < 128 ? ((uint8_t**)WEAPON_DEFS)[w] : nullptr;
    const char* name = def && !IsBadReadPtr(def + WD_WORLD_MODEL, 4) ? *(const char**)(def + WD_WORLD_MODEL) : nullptr;
    if (!name || IsBadReadPtr(name, 8)) return nullptr;
    if (!_strnicmp(name, "xmodel/", 7)) name += 7;
    return LevelModel(name);
}

// "tag_weapon_right" como string del juego, cuando ningun soldado del nivel tiene arma (niveles de tanques)
const char* SlString(const char* text)
{
    uintptr_t base = *(uintptr_t*)SL_STRINGS;
    size_t len = strlen(text) + 1;
    for (int i = 1; i < 0x10000; ++i) {
        const char* p = (const char*)(base + 4 + i * 8);
        if (IsBadReadPtr(p, len)) break;
        if (!memcmp(p, text, len)) return p;
    }
    return nullptr;
}

void CreateBody(int n)
{
    void* parts[3];
    void* weapon = nullptr;
    const char* tag = nullptr;
    int count = FindBodyModels(parts, &weapon, &tag);
    if (count < 2 || !g_humanXAnim) {
        static DWORD lastLog;  // sin soldado para copiar: que hay en los primeros soldados (issue #22, tankhunt)
        if (GetTickCount() - lastLog < 10000) return;
        lastLog = GetTickCount();
        char line[400];
        int len = snprintf(line, sizeof line, "cuerpo %d: sin soldado para copiar (%d partes):", n + 1, count);
        for (int e = MAX_CLIENTS, shown = 0; e < MAX_ENTS && shown < 6 && len < (int)sizeof line - 80; ++e) {
            if (!Entity(e)[0xa4] || Entity(e)[0] != 9) continue;
            uint8_t* d = ClientDObj(e);
            uint8_t* tree = d ? *(uint8_t**)d : nullptr;
            len += snprintf(line + len, sizeof line - len, " %d:%s/%d/%d", e, d && d[0x18] ? ModelName(*(void**)(d + 0x1c)) : "-",
                            d ? d[0x18] : -1, tree ? *(int*)(*(uint8_t**)tree + 4) : -1);
            ++shown;
        }
        Log("%s", line);
        return;
    }
    g_bodyWeapon[n] = *(int*)(GClient(n) + PS_WEAPON);
    if (void* mine = PlayerWeaponModel(n)) {
        weapon = mine;
        if (!tag) tag = SlString("tag_weapon_right");
        if (!tag) weapon = nullptr;
    }
    struct { void* model; const char* tag; int noCollide; } models[4];
    int nm = 0;
    for (int k = 0; k < count; ++k) models[nm++] = {parts[k], nullptr, 1};
    if (weapon) models[nm++] = {weapon, tag, 1};
    if (ClientDObj(n)) FreeClientDObj(n);
    uint8_t* tree = CreateTree(g_humanXAnim);
    CreateClientDObj(n, models, nm, tree);
    g_ownTree[n] = tree;
    g_bodyTree[n] = tree;
    g_bodyAnim[n] = -1;
    for (int a = 0; a < BA_COUNT; ++a) g_animIndex[a] = AnimIndex(g_humanXAnim, kBodyAnimName[a]);
    Log("cuerpo %d: %s + %s%s%s, arma %s (%s)", n + 1, ModelName(parts[0]), ModelName(parts[1]), count > 2 ? " + " : "",
        count > 2 ? ModelName(parts[2]) : "", weapon ? ModelName(weapon) : "-", tag ? tag : "-");
}

int ChooseBodyAnim(int n)
{
    if (g_downed[n]) return BA_DOWNED;
    uint8_t* ps = GClient(n);
    const float* v = (const float*)(ps + PS_VELOCITY);
    float speed = sqrtf(v[0] * v[0] + v[1] * v[1]);
    int pmf = *(int*)(ps + PS_PMFLAGS);
    if (pmf & PMF_PRONE) return speed < 5 ? BA_PRONE : BA_PRONE_CRAWL;
    bool crouch = pmf & PMF_DUCKED;
    if (speed < 5) return crouch ? BA_CROUCH : BA_IDLE;
    float rel = atan2f(v[1], v[0]) * 180.0f / 3.14159265f - *(float*)(ps + PS_YAW);
    rel -= 360.0f * floorf((rel + 180.0f) / 360.0f);  // a [-180, 180)
    if (fabsf(rel) <= 50) return crouch ? BA_CROUCH_FWD : speed < 120 ? BA_WALK : BA_RUN;
    if (fabsf(rel) >= 130) return crouch ? BA_CROUCH_BACK : BA_BACK;
    return rel > 0 ? (crouch ? BA_CROUCH_LEFT : BA_LEFT) : (crouch ? BA_CROUCH_RIGHT : BA_RIGHT);
}

uint8_t* TreeInfo(uint8_t* tree, int node, bool alloc)
{
    uint16_t* slot = (uint16_t*)(tree + 8 + node * 2);
    if (!*slot && alloc) {
        uint8_t* t = tree;
        uint8_t* info;
        asm volatile("push %2\n\tcall *%3\n\tadd $4, %%esp" : "=a"(info), "+S"(t) : "r"(node), "r"(XANIM_ALLOC_INFO)
                     : "ecx", "edx", "memory");
        if (!info) return nullptr;
        memset(info + 0xc, 0, 0x1c);
        *(uint16_t*)(info + 2) = 0xffff;
        *(uint16_t*)info = *(uint16_t*)(info + 4) = *(uint16_t*)(info + 6) = 0;
    }
    return *slot ? (uint8_t*)XANIM_INFOS + *slot * INFO_SIZE : nullptr;
}

// Elige la animacion; el tiempo lo avanza el juego, como a la IA (0x476490 corre sobre estos arboles en cada frame del
// servidor). Avanzarlo tambien aca lo hacia ir al doble y a saltos (hora anterior pisada), y el que se une recibia ese
// estado roto: el cuerpo del host casi sin animacion.
void AnimateBody(int n)
{
    uint8_t* tree = g_bodyTree[n];
    uint8_t* xanim = *(uint8_t**)tree;
    int size = *(int*)(xanim + 4);
    int want = ChooseBodyAnim(n), leaf = g_animIndex[want];
    if (leaf <= 0 || want == g_bodyAnim[n]) return;
    for (int a = 0; a < size; ++a)  // todo apagado y la cadena hoja -> raiz con peso 1
        if (uint8_t* info = TreeInfo(tree, a, false)) *(float*)(info + 0x1c) = *(float*)(info + 0x20) = 0;
    for (int node = leaf;; node = *(uint16_t*)(XAnimNode(xanim, node) + 2)) {
        uint8_t* info = TreeInfo(tree, node, true);
        if (info) *(float*)(info + 0x1c) = *(float*)(info + 0x20) = *(float*)(info + 0x24) = 1;
        if (!node) break;
    }
    g_bodyAnim[n] = want;
}

// El juego anima en cada frame del servidor cada entidad con DObj (bucle en 0x4dac71: XAnimUpdate 0x476490 con unos
// 0,05 s, que avanza tambien los nodos de paso sincronizados), pero empieza en la entidad 1 (0x4dac7a): la 0 es el
// jugador del SP, que no tiene modelo. En coop es el cuerpo del host y se anima aca con la misma funcion.
// cdecl (arbol, 0, segundos, avisar notetracks). Sin avisar: los avisos van a una cola que el bucle del juego reparte
// a la entidad que esta animando, y desde aca terminarian en otra
constexpr uintptr_t XANIM_UPDATE = 0x476490;

// XAnimUpdate deja el tiempo nuevo en info+0xc (vuelta +0x14) calculado desde el confirmado +0x10 (+0x16), y el juego lo
// confirma despues, tambien desde la entidad 1; lo que se dibuja (0x4767b0, al procesar el snapshot) sale del
// confirmado. Sin confirmar, el cuerpo del host quedaba en el primer paso: quieto para el que se une.
void HostAnimateOwnBody()
{
    uint8_t* tree = g_bodyTree[0];
    ((void(__cdecl*)(uint8_t*, int, float, int))XANIM_UPDATE)(tree, 0, 0.05f, 0);
    int size = *(int*)(*(uint8_t**)tree + 4);
    for (int a = 0; a < size; ++a)
        if (uint8_t* info = TreeInfo(tree, a, false)) {
            *(float*)(info + 0x10) = *(float*)(info + 0xc);
            *(uint16_t*)(info + 0x16) = *(uint16_t*)(info + 0x14);
        }
}

// host, cada frame antes de los snapshots
void HostBodies()
{
    bool anyRemote = false;
    for (int n = 1; n < MAX_CLIENTS; ++n) anyRemote |= g_remote[n].active;
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        bool want = anyRemote && *(int*)(GClient(n) + GC_CONNECTED) == 2;
        uint8_t* d = ClientDObj(n);
        bool has = g_bodyTree[n] && d && *(uint8_t**)d == g_bodyTree[n];
        if (!want) {
            if (has) FreeClientDObj(n);
            g_bodyTree[n] = nullptr;
            continue;
        }
        if (!has || g_bodyWeapon[n] != *(int*)(GClient(n) + PS_WEAPON)) CreateBody(n);  // nuevo o cambio de arma
        if (!g_bodyTree[n]) continue;
        AnimateBody(n);
        if (n == 0) HostAnimateOwnBody();
    }
}

// desde los snapshots hasta que el cliente local copia los estados (0x4a4330), los jugadores con cuerpo son entidades
// generales (el cliente, 0x4acf30, no dibuja jugadores y dibuja las generales con su DObj de la tabla del cliente
// 0x77f480) y sin cabeceo
constexpr uint8_t ET_BODY = 0;  // 9 (como soldado) no: el juego lo trata como IA y se cae (0x4e804a)
struct SavedPlayer { uint8_t eType; float pitch, roll; } g_savedPlayer[MAX_CLIENTS];
void PlayersAsBodies(bool on)
{
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        if (!g_bodyTree[n]) continue;
        uint8_t* s = Entity(n);
        if (on) {
            g_savedPlayer[n] = {s[0], *(float*)(s + ES_PITCH), *(float*)(s + ES_ROLL)};
            s[0] = ET_BODY;
            *(float*)(s + ES_PITCH) = *(float*)(s + ES_ROLL) = 0;
        } else {
            s[0] = g_savedPlayer[n].eType;
            *(float*)(s + ES_PITCH) = g_savedPlayer[n].pitch;
            *(float*)(s + ES_ROLL) = g_savedPlayer[n].roll;
        }
    }
}

// ---------- caidos ----------
// Como en CoD1: con algun remoto, un jugador que se queda sin vida cae (no se mueve ni dispara, no recibe dano) y un
// companero lo levanta acercandose y manteniendo Usar 3 s. Si no queda nadie en pie muere el host de verdad: eso es lo
// que hace fallar la mision en el SP y volver al ultimo punto de control con todos. Un remoto no muere nunca (su
// muerte hacia que el host recargue el nivel).
// G_Damage (0x528050, cdecl): targ, inflictor, attacker, dir, point, dano, flags, medio, parte del cuerpo.
// gentity: +0x13c vida, +0x140 vida maxima; gclient +0x108 la vida que muestra el HUD.
constexpr uintptr_t G_DAMAGE = 0x528050;
constexpr int GE_HEALTH = 0x13c, GE_MAXHEALTH = 0x140, GC_HEALTH = 0x108;
constexpr int BUTTON_USE = 8, REVIVE_DIST = 96;
constexpr float REVIVE_SECONDS = 3;
using GDamageFn = void(__cdecl*)(uint8_t*, uint8_t*, uint8_t*, float*, float*, int, int, int, int);
GDamageFn g_gDamage;

bool AnyRemote()
{
    for (int n = 1; n < MAX_CLIENTS; ++n)
        if (g_remote[n].active) return true;
    return false;
}

bool PlayerIn(int n) { return n == 0 || (g_remote[n].active && *(int*)(GClient(n) + GC_CONNECTED) == 2); }

int PlayerOf(const uint8_t* ent)  // numero de jugador de una gentity, o -1
{
    if (!ent) return -1;
    int off = (int)(ent - (const uint8_t*)G_ENTITIES);
    return off >= 0 && off % GENTITY_SIZE == 0 && off / GENTITY_SIZE < MAX_CLIENTS ? off / GENTITY_SIZE : -1;
}

void SetHealth(int n, int h)
{
    *(int*)(Entity(n) + GE_HEALTH) = h;
    *(int*)(GClient(n) + GC_HEALTH) = h;
}

bool AnyOtherStanding(int n)
{
    for (int m = 0; m < MAX_CLIENTS; ++m)
        if (m != n && PlayerIn(m) && !g_downed[m] && *(int*)(Entity(m) + GE_HEALTH) > 0) return true;
    return false;
}

// Mensaje en pantalla para todos, como iprintln/iprintlnbold (0x4ebc00): comando "gm"/"gmb" del servidor al cliente
// local (SV_SendServerCommand 0x44a3b0, ECX = cliente, 0 = el local); su bloque de comandos les llega a los remotos.
void Announce(bool bold, const char* text)
{
    char cmd[256];
    snprintf(cmd, sizeof cmd, "%s \"%s\"", bold ? "gmb" : "gm", text);
    const char* fmt = "%s";
    int cl = 0;
    asm volatile("push %1\n\tpush %2\n\tcall *%3\n\tadd $8, %%esp" : "+c"(cl) : "r"(cmd), "r"(fmt), "r"((uintptr_t)0x44a3b0)
                 : "eax", "edx", "memory");
}

void SetDowned(int n, bool down)
{
    g_downed[n] = down;
    g_reviveTime[n] = 0;
    Log("jugador %d: %s", n + 1, down ? "caido" : "levantado");
    char text[128];
    snprintf(text, sizeof text, down ? "^1Player %d is down^7: get close and hold Use for 3 seconds"
                                     : "^2Player %d was revived", n + 1);
    Announce(down, text);
}

extern bool g_testHurt;
extern uint8_t* g_rideParent[MAX_CLIENTS];
extern DWORD g_rideOff[MAX_CLIENTS];
constexpr int MOD_CRUSH = 9;  // lo aplasta un vehiculo
// el remoto va en un vehiculo que maneja el host (+0xf4 = quien lo usa): blindado de toujane_ride, tanques de libya y 88ridge
bool HostDrives(int n) { return n && g_rideParent[n] && *(int*)(g_rideParent[n] + 0xf4) == 0; }

// Dano entre jugadores: opcion del host (dvar coop2_friendlyfire, boton del menu Co-op). Lo crea "seta" como
// texto: el valor en +8 es el string.
bool FriendlyFire()
{
    uint8_t* d = Dvar_FindVar("coop2_friendlyfire");
    const char* v = d ? *(const char**)(d + 8) : nullptr;
    return v && !IsBadReadPtr(v, 2) && atoi(v) != 0;
}

extern "C" void __cdecl Cod2_GDamage(uint8_t* targ, uint8_t* inflictor, uint8_t* attacker, float* dir, float* point,
                                     int damage, int dflags, int mod, int part)
{
    int n = PlayerOf(targ);
    if (g_role != HOST || !AnyRemote() || n < 0 || !PlayerIn(n)) {
        g_gDamage(targ, inflictor, attacker, dir, point, damage, dflags, mod, part);
        return;
    }
    int a = PlayerOf(attacker);
    if (a >= 0 && a != n && !FriendlyFire()) return;  // sin fuego amigo un jugador no lastima a otro (a si mismo si)
    if (g_downed[n]) return;       // caido: ya no recibe dano
    // En el vehiculo que maneja el host (el blindado de toujane_ride) el juego no le saca vida al que maneja; el remoto va
    // enganchado al mismo vehiculo y lo volteaban en unos segundos.
    if (HostDrives(n)) return;
    // Recien bajado de un vehiculo que sigue andando: queda suelto adentro hasta ir al lado del host (HostRides), y al que
    // el vehiculo no puede correr el juego lo aplasta (0x50fe40, 999999 de dano). Camion de beltot, issue #37.
    if (mod == MOD_CRUSH && GetTickCount() - g_rideOff[n] < 4000) return;
    // El dano final depende de la parte del cuerpo y la dificultad (G_Damage lo escala): se aplica con la vida
    // inflada para que no muera adentro, se mide cuanto bajo y recien ahi se decide entre herido, caido o muerto.
    constexpr int BOOST = 100000;
    int health = *(int*)(targ + GE_HEALTH);
    SetHealth(n, health + BOOST);
    g_gDamage(targ, inflictor, attacker, dir, point, damage, dflags, mod, part);
    int left = *(int*)(targ + GE_HEALTH) - BOOST;
    Log("dano al jugador %d: %d (medio %d, atacante %d) -> vida %d", n + 1, damage, mod,
        attacker ? (int)(attacker - (uint8_t*)G_ENTITIES) / GENTITY_SIZE : -1, left);
    // Muerte que pide el script: dodamage sin atacante por mas que la vida. En decoytown, perimeter() le da al que sale
    // del perimetro vida + 100 cada 0,1 s mientras tenga vida: en el SP muere y falla la mision, y como caido, al
    // levantarlo volvia a caer sin fin (issue #28). Para el host es muerte de verdad, como en el SP.
    bool scriptKill = n == 0 && !attacker && mod == 0 && damage > health && !g_testHurt;
    if (left > 0) {
        SetHealth(n, left);
    } else if (AnyOtherStanding(n) && !scriptKill) {
        SetHealth(n, 1);
        SetDowned(n, true);
    } else {
        if (scriptKill) Log("jugador 1: el script lo mata (%d de dano sin atacante) -> muere el host", damage);
        else Log("jugador %d: cayo el ultimo en pie -> muere el host", n + 1);
        if (n != 0) {
            SetHealth(n, 1);
            SetDowned(n, true);
        }
        if (g_downed[0]) g_downed[0] = false;
        SetHealth(0, 1);
        g_gDamage(Entity(0), inflictor, attacker, dir, point, BOOST, dflags, mod, part);
    }
}

// caido: el usercmd queda sin movimiento ni botones (sigue mirando)
void DownedCmd(uint8_t* cmd)
{
    *(int*)(cmd + 4) = 0;
    cmd[0x18] = cmd[0x19] = cmd[0x1a] = 0;
}

// host, cada frame: un companero en pie cerca manteniendo Usar lo levanta. Entre PCs se cortaba a cada rato (issue
// #13: intentos de 0,3-0,5 s, de soltar Usar un instante o salirse del radio, y cada corte volvia a cero): Usar cuenta
// hasta REVIVE_USE_MS despues de soltarlo, y el avance se pierde recien tras REVIVE_RESET_MS sin nadie ayudando.
constexpr DWORD REVIVE_USE_MS = 600, REVIVE_RESET_MS = 1500;
DWORD g_useAt[MAX_CLIENTS], g_helpedAt[MAX_CLIENTS];
void HostDowned(float dt)
{
    DWORD now = GetTickCount();
    for (int m = 0; m < MAX_CLIENTS; ++m)
        if (PlayerIn(m) && (*(int*)(Client(m) + CL_LASTUSERCMD + 4) & BUTTON_USE)) g_useAt[m] = now;
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        if (!g_downed[n]) continue;
        if (!PlayerIn(n)) {
            g_downed[n] = false;
            continue;
        }
        const float* o = (const float*)(GClient(n) + PS_ORIGIN);
        int helper = -1;
        for (int m = 0; m < MAX_CLIENTS && helper < 0; ++m) {
            if (m == n || !PlayerIn(m) || g_downed[m]) continue;
            const float* q = (const float*)(GClient(m) + PS_ORIGIN);
            float dx = o[0] - q[0], dy = o[1] - q[1], dz = o[2] - q[2];
            if (dx * dx + dy * dy + dz * dz < REVIVE_DIST * REVIVE_DIST && now - g_useAt[m] < REVIVE_USE_MS) helper = m;
        }
        bool helped = helper >= 0;
        if (helped && g_reviveTime[n] == 0)
            Log("jugador %d levanta al %d (botones %x)", helper + 1, n + 1, *(int*)(Client(helper) + CL_LASTUSERCMD + 4));
        if (helped) {
            // barra de avance como en CoD1/UO (issue #13): un aviso al empezar y uno por segundo, para los dos
            int before = (int)g_reviveTime[n];
            if (g_reviveTime[n] == 0 || (int)(g_reviveTime[n] + dt) != before) {
                constexpr int W = 15;
                int done = (int)((g_reviveTime[n] + dt) / REVIVE_SECONDS * W);
                done = done > W ? W : done;
                char text[128];
                snprintf(text, sizeof text, "^2Reviving player %d  ^2%.*s^7%.*s", n + 1, done, "|||||||||||||||", W - done,
                         "|||||||||||||||");
                Announce(false, text);
            }
            g_reviveTime[n] += dt;
            g_helpedAt[n] = now;
        } else if (g_reviveTime[n] > 0 && now - g_helpedAt[n] > REVIVE_RESET_MS) {
            Log("jugador %d: nadie lo levanta, se pierde el avance (%.1f s)", n + 1, g_reviveTime[n]);
            g_reviveTime[n] = 0;
        }
        if (g_reviveTime[n] >= REVIVE_SECONDS) {
            int max = *(int*)(Entity(n) + GE_MAXHEALTH);
            SetHealth(n, max > 1 ? max / 2 : 50);
            SetDowned(n, false);
        }
    }
}

// host, en cada frame: quien esta caido y donde, para la brujula de todos. Un companero lejos no viene en el snapshot
// (el host no lo ve), por eso va la posicion.
void HostFallen()
{
    g_fallen.mask = 0;
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        if (!g_downed[n] || !PlayerIn(n)) continue;
        g_fallen.mask |= 1 << n;
        memcpy(g_fallen.pos[n], GClient(n) + PS_ORIGIN, sizeof g_fallen.pos[n]);
    }
    if (!g_fallen.mask) return;
    g_fallen.at = GetTickCount();
    Packet p(M_FALLEN);
    p.Put(g_fallen.mask);
    p.Put(g_fallen.pos);
    for (int n = 1; n < MAX_CLIENTS; ++n)
        if (g_remote[n].active && PlayerIn(n)) p.Send(g_remote[n].addr);
}

// ---------- vida de los remotos ----------
// La vida en el SP la maneja maps\_gameskill.gsc solo para level.player (el host): playerHealthRegen la recupera y
// healthOverlay pone la sangre en pantalla, un elemento de HUD con el material overlay_low_health. Los elementos de HUD
// del SP son de todos (cada playerState lleva una copia: gclient +0x5c0, 256 de 0x80 bytes), asi que el remoto veia la
// sangre del host y su propia vida no volvia nunca. Como hace el script en dificultad normal: sin dano por 2 s vuelve a
// la maxima; por debajo del 35% espera 3 s y sube un 10% cada 50 ms. En su copia del HUD la sangre sigue su vida.
constexpr int PS_HUD = 0x5c0, HUD_ELEMS = 256, HUD_SIZE = 0x80, HE_ALPHA = 0x23, HE_FADE_TIME = 0x2c, HE_MATERIAL = 0x3c;
constexpr float LOW_HEALTH = 0.35f;
int g_lastHealth[MAX_CLIENTS];
DWORD g_hurtAt[MAX_CLIENTS], g_regenAt[MAX_CLIENTS];

// La vida maxima del jugador esta dos veces: la del cliente (0x8624, la de la dificultad: 500, 275, 165 o 115) y la de la
// entidad, que _load.gsc copia de la vida con la que empieza el nivel, y esa viene de la mision anterior. Si cambio la
// dificultad quedan distintas: con 165 de 500 autoSaveHealthCheck (_autosave.gsc) ve menos de la mitad y no se graba
// ningun punto de control en todo el nivel (duhoc_defend, issue #35), y los remotos entran con la otra. Vale la del cliente.
constexpr int GC_MAXHEALTH = 0x8624;
void HostRemoteHealth()
{
    DWORD now = GetTickCount();
    int hostMax = *(int*)(GClient(0) + GC_MAXHEALTH), *entMax = (int*)(Entity(0) + GE_MAXHEALTH);
    if (hostMax > 0 && *entMax > 0 && *entMax != hostMax) {
        Log("host: vida maxima %d, la de la dificultad es %d", *entMax, hostMax);
        *entMax = hostMax;
    }
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!PlayerIn(n) || g_downed[n]) {
            g_lastHealth[n] = 0;
            continue;
        }
        int h = *(int*)(Entity(n) + GE_HEALTH), max = *(int*)(Entity(n) + GE_MAXHEALTH);
        if (h < g_lastHealth[n]) g_hurtAt[n] = now;
        if (h > 0 && h < max) {
            DWORD since = now - g_hurtAt[n];
            if (h > max * LOW_HEALTH) {
                if (since >= 2000) h = max;
            } else if (since >= 3000 && now - g_regenAt[n] >= 50) {
                h = h + max / 10 < max ? h + max / 10 : max;
                g_regenAt[n] = now;
            }
            if (h != *(int*)(Entity(n) + GE_HEALTH)) SetHealth(n, h);
        }
        g_lastHealth[n] = h;
    }
}

// Recoger objetos (issue #13): el paso de toques (0x4e7320, EDI = entidad) lo corre G_RunFrame solo para el jugador del
// SP ([0x1c60504] = entidad 0, llamada en 0x4da9af), asi que los remotos no agarraban granadas ni municion del piso.
// Despues de cada frame se corre para cada remoto, con las condiciones del juego (0x4e8281..0x4e8299: gclient +0x8628
// y +0x862c en 0, pm_type < 4) pero solo con objetos (eType 2, ver Cod2_TouchItemFilter): los disparadores del nivel
// siguen siendo solo del host, como en CoD1.
extern "C" {
volatile uint8_t g_touchItemsOnly, g_skipItem;
}
// Armas que el nivel puso en el mapa (las que habia al empezar, no las que tiran los soldados) y que el script del
// nivel espera que tenga level.player (el host): la ultima de esas no la agarra un remoto, queda para el host. El
// tutorial de moscow espera el Mosin de la mesa (hay uno solo) y la PPSh (issue #13) y downtown_sniper el Mosin con mira
// del objetivo (issue #27): si se lo llevaba un remoto el nivel quedaba trabado. Son los unicos bucles de los scripts
// del SP que esperan un arma del jugador; con las demas armas el remoto no podia agarrar, por ejemplo, el Gewehr con
// mira hasta que el host la levantaba (issue #25).
bool ScriptWaitsForWeapon(const char* name)
{
    static const struct { const char *map, *weapon; } kWaits[] = {
        {"moscow", "mosin_nagant"}, {"moscow", "ppsh"}, {"downtown_sniper", "mosin_nagant_sniper"}};
    for (auto& w : kWaits)
        if (!_stricmp(MapName(), w.map) && !_stricmp(name, w.weapon)) return true;
    return false;
}
uint16_t g_mapItem[MAX_ENTS];  // objeto (ent+0x158) + 1 de cada arma que estaba al empezar el nivel
uint8_t g_mapItemLogged[MAX_ENTS];
void MarkMapItems()
{
    for (int e = 0; e < MAX_ENTS; ++e) {
        uint8_t* ent = Entity(e);
        g_mapItem[e] = e >= MAX_CLIENTS && ent[0] == 2 ? *(uint16_t*)(ent + 0x158) + 1 : 0;
        g_mapItemLogged[e] = 0;
    }
}
// "Reiniciar nivel" es fast_restart (0x446f20): vuelve a empezar sin recargar el mapa y la tabla de sonidos del host
// queda en otro orden que la del remoto, que si carga el mapa de cero. El remoto leia mal los sonidos en bucle de las
// entidades y cortaba con "tried to blend between sound aliases 'weap_mg42_loop' and 'weap_mg42_loop_plr'" (issue
// #13). Con remotos se carga el mapa de nuevo, como al empezar el nivel.
extern "C" int __cdecl Cod2_FastRestart()
{
    bool remotes = false;
    for (int n = 1; n < MAX_CLIENTS; ++n) remotes |= g_remote[n].active;
    if (g_role != HOST || !remotes || !*MapName()) return 0;
    char cmd[96];
    snprintf(cmd, sizeof cmd, "map %s\n", MapName());
    Log("host: reiniciar el nivel con remotos: se carga %s de nuevo", MapName());
    Cbuf_AddText(cmd);
    return 1;
}

extern "C" int __cdecl RemoteSkipItem(uint8_t* ent)
{
    int e = (int)(ent - Entity(0)) / GENTITY_SIZE;
    uint16_t idx = *(uint16_t*)(ent + 0x158);
    if (e < MAX_CLIENTS || e >= MAX_ENTS || g_mapItem[e] != idx + 1) return 0;
    const uint8_t* item = (const uint8_t*)0x5a66f8 + idx * 0x2c;  // tipo +0x1c (1 = arma), arma +0x20
    int w = *(const int*)(item + 0x20);
    if (*(const int*)(item + 0x1c) != 1 || w <= 0 || w >= 128) return 0;
    const uint8_t* def = ((const uint8_t**)0x1c64548)[w];
    const char* name = def && !IsBadReadPtr(*(const char* const*)def, 1) ? *(const char* const*)def : "";
    if (!ScriptWaitsForWeapon(name)) return 0;
    // si el host ya la tiene (bits de armas en ps+0x518) o queda otra igual en el piso, el remoto se la lleva: solo la
    // ultima de cada una queda para el host (con todas bloqueadas el remoto no podia agarrar las PPSh de moscow)
    if (GClient(0)[0x518 + (w >> 3)] & (1 << (w & 7))) return 0;
    for (int o = MAX_CLIENTS; o < MAX_ENTS; ++o) {
        uint8_t* other = Entity(o);
        if (o != e && other[0] == 2 && other[0xa4] && *(uint16_t*)(other + 0x158) == idx) return 0;
    }
    if (!g_mapItemLogged[e]) Log("arma del mapa %d (%s): es la ultima, la agarra solo el host", e, name);
    g_mapItemLogged[e] = 1;
    return 1;
}
// Agarrar manteniendo F (0x5341a0: EBX = objeto, arg = jugador) no pasa por el paso de toques: un remoto podia cambiar
// su arma por el Mosin del tutorial igual. Las armas del mapa quedan para el host tambien asi.
extern "C" int __cdecl RemoteSkipUse(uint8_t* item, uint8_t* player)
{
    int n = (int)(player - Entity(0)) / GENTITY_SIZE;
    return g_role == HOST && n >= 1 && n < MAX_CLIENTS && g_remote[n].active && item[0] == 2 && RemoteSkipItem(item);
}
// G_FreeEntity (0x4d7ba4) limpia lo que apuntaba a la entidad borrada solo en el cliente del jugador 1: el objeto que se
// agarra manteniendo F (+0x86a4), el que se mira (+0x580) y +0x8678. A un remoto le quedaba el numero de un arma ya
// borrada (el host agarro el Mosin que el remoto tenia con F) y 0x534350 escribia en el cliente nulo del arma: el host
// se cerraba en 0x5343a5. Se limpia en todos los jugadores.
extern "C" void __cdecl FreeEntityRefs(uint8_t* ent, int num, uint8_t* none, int noEnt)
{
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        uint8_t* cl = *(uint8_t**)(Entity(n) + GE_CLIENT);
        if (!Entity(n)[0xa4] || !cl) continue;  // r.inUse
        if (*(uint8_t**)(cl + 0x8678) == ent) *(uint8_t**)(cl + 0x8678) = none;
        if (*(int*)(cl + 0x86a4) == num) *(int*)(cl + 0x86a4) = noEnt;
        if (*(int*)(cl + 0x580) == num) *(int*)(cl + 0x580) = noEnt;
    }
}
void HostRemoteTouch()
{
    static DWORD marked;
    if (marked != g_levelStart) marked = g_levelStart, MarkMapItems();
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        uint8_t* gc = GClient(n);
        if (!g_remote[n].active || *(int*)(gc + GC_CONNECTED) != 2 || g_downed[n]) continue;
        if (*(int*)(gc + 0x8628) || *(int*)(gc + 0x862c) || *(int*)(gc + 4) >= 4) continue;
        uint8_t* ent = Entity(n);
        g_touchItemsOnly = 1;
        asm volatile("call *%1" : "+D"(ent) : "r"((uintptr_t)0x4e7320) : "eax", "ecx", "edx", "memory");
        g_touchItemsOnly = 0;
    }
}

// numero de un configstring (indices de string u16 en 0x815420): materiales desde 0x6ed (0x80), textos localizados
// desde 0x4ed (0x200, sin el "&"); 0 si no esta
int ConfigIndex(int first, int count, const char* name)
{
    const uint16_t* cs = (const uint16_t*)0x815420 + first;
    for (int i = 1; i < count && cs[i]; ++i)
        if (!_stricmp((const char*)(*(uintptr_t*)SL_STRINGS + 4 + cs[i] * 8), name)) return i;
    return 0;
}

// antes de armar el snapshot del remoto n: la sangre de su HUD titila (como redFlashingOverlay, cada 0,8 s) si su vida
// esta por debajo del 35%; si no, no se ve. Lo mismo el cartel "GET TO COVER" del script (create_warning_elem).
constexpr int HE_TEXT = 0x74;
void RemoteHealthOverlay(int n)
{
    int mat = ConfigIndex(0x6ed, 0x80, "overlay_low_health"), text = ConfigIndex(0x4ed, 0x200, "GAME_GET_TO_COVER");
    if (!mat && !text) return;
    int h = *(int*)(Entity(n) + GE_HEALTH), max = *(int*)(Entity(n) + GE_MAXHEALTH);
    bool low = max > 0 && h <= max * LOW_HEALTH;
    float t = (GetTickCount() % 800) / 800.0f;
    for (int i = 0; i < HUD_ELEMS; ++i) {
        uint8_t* e = GClient(n) + PS_HUD + i * HUD_SIZE;
        if (!*(int*)e) break;
        if (mat && *(int*)(e + HE_MATERIAL) == mat) e[HE_ALPHA] = low ? (uint8_t)(255 * (0.5f + 0.5f * fabsf(1 - 2 * t))) : 0;
        else if (text && *(int*)(e + HE_TEXT) == text) e[HE_ALPHA] = low ? 255 : 0;
        else continue;
        *(int*)(e + HE_FADE_TIME) = 0;  // sin el desvanecido que arranco el script del host
    }
}

// prueba: coop2hurt <jugador 1-4> [dano] -> G_Damage del mundo sobre ese jugador (cae como con un enemigo, no cuenta como
// la muerte que pide un script, ver Cod2_GDamage)
bool g_testHurt;
void Cmd_Hurt()
{
    if (*(int*)0x6c0280 < 2) return;
    const char** argv = (const char**)0x6bb680;
    int n = atoi(argv[1]) - 1, damage = *(int*)0x6c0280 > 2 ? atoi(argv[2]) : 100000;
    if (n < 0 || n >= MAX_CLIENTS || !PlayerIn(n)) return;
    g_testHurt = true;
    Cod2_GDamage(Entity(n), nullptr, nullptr, nullptr, nullptr, damage, 0, 0, 0);
    g_testHurt = false;
    Log("coop2hurt %d %d -> vida %d", n + 1, damage, *(int*)(Entity(n) + GE_HEALTH));
}

// prueba: coop2bring <jugador 1-4> x y z -> lo lleva ahi (ps.origin, sin velocidad); coop2ammo <jugador> -> municion
// de reserva (ps +0xf8) que no es cero y la marca de no recoger solo (gclient +0x86ac, setautopickup)
void Cmd_Bring()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 5) return;
    int n = atoi(argv[1]) - 1;
    if (n < 0 || n >= MAX_CLIENTS || !PlayerIn(n)) return;
    float* o = (float*)(GClient(n) + PS_ORIGIN);
    for (int i = 0; i < 3; ++i) o[i] = (float)atof(argv[2 + i]);
    memset(GClient(n) + PS_VELOCITY, 0, 12);
    memcpy(Entity(n) + 0xdc, o, 12);  // r.currentOrigin (el paso de toques busca con la entidad) y es.pos.trBase
    memcpy(Entity(n) + 0x20, o, 12);
    Log("coop2bring %d -> %.0f %.0f %.0f", n + 1, o[0], o[1], o[2]);
}
void Cmd_Ammo()
{
    const char** argv = (const char**)0x6bb680;
    int n = *(int*)0x6c0280 > 1 ? atoi(argv[1]) - 1 : 0;
    if (n < 0 || n >= MAX_CLIENTS || !PlayerIn(n)) return;
    char buf[512];
    const float* o = (const float*)(GClient(n) + PS_ORIGIN);
    int len = snprintf(buf, sizeof buf, "coop2ammo %d en %.0f %.0f %.0f: sin recoger solo %d, municion", n + 1, o[0], o[1], o[2],
                       *(int*)(GClient(n) + 0x86ac));
    for (int w = 0; w < 128 && len < (int)sizeof buf - 16; ++w)
        if (int a = *(int*)(GClient(n) + 0xf8 + w * 4)) len += snprintf(buf + len, sizeof buf - len, " %d:%d", w, a);
    len += snprintf(buf + len, sizeof buf - len, ", cargador");  // +0x2f8 (las granadas van aca)
    for (int w = 0; w < 128 && len < (int)sizeof buf - 16; ++w)
        if (int a = *(int*)(GClient(n) + 0x2f8 + w * 4)) len += snprintf(buf + len, sizeof buf - len, " %d:%d", w, a);
    Log("%s", buf);
}
// prueba: coop2msg <cliente -1..3> <texto> -> aviso del juego ("gm") a ese cliente por SV_GameSendServerCommand
void Cmd_Msg()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 3) return;
    char text[256];
    snprintf(text, sizeof text, "gm \"%s\"", argv[2]);
    int c = atoi(argv[1]);
    const char* t = text;
    asm volatile("call *%2" : "+c"(c), "+a"(t) : "r"((uintptr_t)0x447740) : "edx", "memory");
}
// prueba: coop2touch <jugador 1-4> -> toca los objetos (eType 2, ent+0) a menos de 64 unidades como el paso de toques
// (0x4e7320): manejador de toque de la tabla 0x5a573c + ent[+0x116] * 0x2c, cdecl (objeto, jugador, 1)
void Cmd_Touch()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 2) return;
    int n = atoi(argv[1]) - 1;
    if (n < 0 || n >= MAX_CLIENTS || !PlayerIn(n)) return;
    const float* o = (const float*)(GClient(n) + PS_ORIGIN);
    for (int e = MAX_CLIENTS; e < MAX_ENTS; ++e) {
        uint8_t* ent = Entity(e);
        if (ent[0] != 2) continue;
        const float* p = (const float*)(ent + 0xdc);
        float dx = p[0] - o[0], dy = p[1] - o[1], dz = p[2] - o[2];
        if (dx * dx + dy * dy + dz * dz > 64 * 64) continue;
        auto touch = *(void(__cdecl**)(uint8_t*, uint8_t*, int))(0x5a573c + ent[0x116] * 0x2c);
        // por que se puede o no agarrar (0x4fad50: EAX = ps, ECX = objeto, pila = tocado; 0x4dcc00: ESI = ps, pila = arma)
        const uint8_t* item = (const uint8_t*)0x5a66f8 + *(uint16_t*)(ent + 0x158) * 0x2c;
        int type = *(const int*)(item + 0x1c), w = *(const int*)(item + 0x20);
        const uint8_t* def = type == 1 && w > 0 && w < 128 ? ((const uint8_t**)0x1c64548)[w] : nullptr;
        uint8_t* ps = GClient(n);
        int grab, room = -1, has = def ? (*(uint32_t*)(ps + 0x518 + (w >> 5) * 4) >> (w & 31)) & 1 : -1;
        {
            uint8_t *a = ps, *c = ent;
            asm volatile("push $1\n\tcall *%2\n\tadd $4, %%esp" : "+a"(a), "+c"(c) : "r"((uintptr_t)0x4fad50) : "edx", "memory");
            grab = (int)(uintptr_t)a;
        }
        if (def) {
            int r;
            asm volatile("push %2\n\tcall *%3\n\tadd $4, %%esp" : "=a"(r) : "S"(ps), "g"(w), "r"((uintptr_t)0x4dcc00)
                         : "ecx", "edx", "memory");
            room = r;
        }
        Log("coop2touch %d: objeto %d a %.0f %.0f %.0f, manejador %p, tipo %d arma %d (%s, clase %d, +0x84 %d), la tiene %d,"
            " lugar %d, se puede agarrar %d", n + 1, e, p[0], p[1], p[2], (void*)touch, type, w,
            def && !IsBadReadPtr(*(const char* const*)def, 1) ? *(const char* const*)def : "?",
            def ? *(const int*)(def + 0x7c) : -1, def ? *(const int*)(def + 0x84) : -1, has, room, grab);
        if (touch) touch(ent, Entity(n), 1);
    }
}

// prueba: coop2clientcs <numero> <texto> -> cambia un configstring en la copia del cliente (ver ClientSetConfigString)
void Cmd_ClientCs()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 3) return;
    int i = atoi(argv[1]);
    if (i <= 0 || i >= 0x800) return;
    char before[128];
    snprintf(before, sizeof before, "%s", ClientConfigString(i));
    ClientSetConfigString(i, argv[2]);
    Log("coop2clientcs %d: %s -> %s", i, before, ClientConfigString(i));
}

// prueba: coop2save -> punto de control como el savegame() de los scripts (0x4f3a30): autosave/<mapa> por
// SV_AddPendingSave (0x44a140: EDI = 1 autoguardado, EBX = archivo; descripcion, captura, 2)
void Cmd_Save()
{
    static char file[64];
    snprintf(file, sizeof file, "autosave/%s", MapName());
    const char *desc = "", *shot = "_default";
    int r, autosave = 1;
    char* f = file;
    asm volatile("push $2\n\tpush %4\n\tpush %3\n\tcall *%5\n\tadd $12, %%esp"
                 : "=a"(r), "+D"(autosave), "+b"(f) : "r"(desc), "r"(shot), "r"((uintptr_t)0x44a140) : "ecx", "edx", "memory");
    Log("coop2save %s -> %d", file, r);
}

// prueba: coop2weapons -> arma en la mano (+0xb0), ranuras (+0x528) y bits de armas (+0x518) de cada jugador
void Cmd_Weapons()
{
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        if (!PlayerIn(n)) continue;
        const uint8_t* ps = GClient(n);
        auto name = [](int w) {
            const uint8_t* def = w > 0 && w < MAX_WEAPONS ? ((const uint8_t**)WEAPON_DEFS)[w] : nullptr;
            return def ? *(const char* const*)def : "-";
        };
        char line[512];
        int len = snprintf(line, sizeof line, "armas %d: mano %d (%s), ranuras", n + 1, *(const int*)(ps + 0xb0),
                           name(*(const int*)(ps + 0xb0)));
        for (int k = 0; k < 8; ++k) len += snprintf(line + len, sizeof line - len, " %d", ps[0x528 + k]);
        len += snprintf(line + len, sizeof line - len, ", tiene");
        for (int w = 1; w < MAX_WEAPONS && len < 480; ++w)
            if (ps[0x518 + (w >> 3)] & (1 << (w & 7))) len += snprintf(line + len, sizeof line - len, " %d:%s", w, name(w));
        Log("%s", line);
    }
    char table[2048];
    int len = snprintf(table, sizeof table, "tabla de armas (%d):", *(int*)WEAPON_COUNT);
    for (int w = 1; w <= *(int*)WEAPON_COUNT && w < MAX_WEAPONS && len < 2000; ++w) {
        const uint8_t* def = ((const uint8_t**)WEAPON_DEFS)[w];
        len += snprintf(table + len, sizeof table - len, " %d:%s", w, def ? *(const char* const*)def : "-");
    }
    Log("%s", table);
}

// ---------- host ----------
// El script del nivel arma solo al jugador 1 (level.player): el remoto entra con el mismo equipo que el host.
// playerState: +0xac granada (offHandIndex), +0xb0 arma, +0xc0 modelo de la vista, +0xf8 municion de reserva[128],
// +0x2f8 cargador[128], +0x4f8..+0x537 bits de armas que tiene
void CopyLoadout(int n)
{
    uint8_t *from = GClient(0), *to = GClient(n);
    struct { int at, len; } parts[] = {{0xac, 8}, {0xc0, 4}, {0xf8, 0x538 - 0xf8}};
    for (auto& r : parts) memcpy(to + r.at, from + r.at, r.len);
}

// "carga este mapa y volve a entrar": al que se une desde otro mapa o el menu, y a los que el host ya no conoce
// (cargo un punto de control o cambio de nivel)
void SendRejoin(const sockaddr_in& to, bool now = false)
{
    static DWORD last;
    if (!now && GetTickCount() - last < 500) return;
    last = GetTickCount();
    Packet p(M_REJOIN);
    const char* map = MapName();
    p.Put(map, (int)strlen(map) + 1);
    // sus armas en orden (ver JoinerRegisterHostWeapons)
    int count = *(int*)WEAPON_COUNT;
    for (int i = 1; i <= count && i < MAX_WEAPONS; ++i) {
        const uint8_t* def = ((const uint8_t**)WEAPON_DEFS)[i];
        const char* name = def ? *(const char* const*)def : nullptr;
        int l = name ? (int)strnlen(name, 63) : 0;
        if (!l || p.len + l + 1 > MOD_PACKET) break;
        p.Put(name, l);
        p.Put<uint8_t>(0);
    }
    p.Send(to);
}

// El que se une manda en M_JOIN, despues del mapa y su nombre, su tabla de armas en orden. Al pasar de mision el aviso
// de cargar el mapa sale en G_InitGame, con la tabla del host a medio armar (las 4 fijas): el que se une registraba esas
// y el resto en el orden de su nivel, mientras que el host suma primero las que trae de la mision anterior. Los numeros
// de arma no coincidian y el remoto veia otras armas, una de mas (issue #26). Si no coincide, que cargue de nuevo, ya
// con la tabla completa (3 veces por minuto, por si un arma no se puede registrar alla).
bool JoinerWeaponsMatch(const sockaddr_in& from, const uint8_t* body, int len)
{
    if (len <= 0 || body[len - 1]) return true;
    const char* end = (const char*)body + len;
    const char* at = (const char*)body + strlen((const char*)body) + 1;  // despues del mapa: el nombre (vacio sin Steam)
    if (at < end) at += strlen(at) + 1;                                   // y despues las armas
    int count = *(int*)WEAPON_COUNT, i = 1;
    for (; i <= count && i < MAX_WEAPONS; ++i) {
        const uint8_t* def = ((const uint8_t**)WEAPON_DEFS)[i];
        const char* mine = def ? *(const char* const*)def : "";
        const char* theirs = at < end ? at : "";  // "": alla tiene menos armas
        if (at < end) at += strlen(at) + 1;
        if (_stricmp(mine, theirs)) {
            static sockaddr_in last;
            static DWORD lastAt;
            static int tries;  // el aviso es UDP: si se pierde, el que se une vuelve a pedir al segundo
            if (!SameAddr(last, from) || GetTickCount() - lastAt >= 60000) tries = 0;
            if (tries >= 3) {
                Log("host: el arma %d del jugador que entra sigue distinta (%s aca, %s alla): entra igual", i, mine, theirs);
                return true;
            }
            last = from, lastAt = GetTickCount(), ++tries;
            Log("host: el arma %d del jugador que entra es otra (%s aca, %s alla): que cargue de nuevo", i, mine, theirs);
            return false;
        }
    }
    return true;
}

// El juego tiene 33 objetivos para la IA (32 soldados y el jugador). Con el nivel lleno, ClientConnect cortaba la partida
// del host con "No sentient for player" (toujane_ride elegida del menu, issue #33) y ademas salia con la init de caminos
// tapada (ver abajo): en la carga siguiente el nivel no la hacia y se cerraba en 0x518c50.
constexpr uintptr_t LEVEL_SENTIENTS = 0x1c60518;
int FreeSentients()
{
    const uint8_t* s = *(const uint8_t**)LEVEL_SENTIENTS;
    int free = 0;
    for (int i = 0; s && i < 33; ++i) free += !s[i * 0x44 + 0x3e];
    return free;
}
constexpr char PATH_INIT_BYTES[] = "\xe8\x73\xdc\x02\x00";
void RestorePathInit()
{
    if (!memcmp((void*)PATH_INIT_CALL, "\x0F\x1F\x44\x00\x00", 5)) hook::Write(PATH_INIT_CALL, PATH_INIT_BYTES, 5);
}

// Aparicion de un soldado (0x4fc640): pide un lugar de soldado (0x4fc8d0, 32) y despues uno de objetivo de la IA (33).
// Con los 32 ocupados, si es de los que tienen que aparecer (spawnflags 2) el juego saca al menos importante (0x4fcaf0)
// y reintenta. Cada remoto usa un objetivo: con 31 soldados el primer pedido salia bien, el segundo no, y el soldado no
// aparecia nunca (en duhoc_assault, el que vuela la puerta: no se podia seguir, issue #33). Sin objetivos libres se
// contesta como con los 32 ocupados y el juego hace lugar igual que en el SP.
extern "C" int __cdecl Cod2_NoActorRoom()
{
    return g_role == HOST && *(uint8_t**)LEVEL_SENTIENTS && !FreeSentients();
}

// el pedido de entrada que espera un lugar: se atiende apenas muere un soldado (ver HostWaitingJoin)
struct { sockaddr_in from; uint8_t body[MOD_PACKET]; int len; DWORD at; } g_waitJoin;

void HostJoin(const sockaddr_in& from, const uint8_t* body, int len)
{
    if (!g_lobby.Touch(from, JoinName(body, len), GetTickCount())) Log("lobby: lista llena, %s:%d no se muestra",
                                                                       inet_ntoa(from.sin_addr), ntohs(from.sin_port));
    int n = 0;
    for (int i = 1; i < MAX_CLIENTS && !n; ++i)
        if (g_remote[i].active && SameAddr(g_remote[i].addr, from)) n = i;
    if (!n) {
        const char* theirs = len > 0 && !body[len - 1] ? (const char*)body : "";
        if (_stricmp(theirs, MapName())) {
            Log("host: %s:%d pide entrar desde \"%s\": que cargue %s", inet_ntoa(from.sin_addr), ntohs(from.sin_port),
                theirs, MapName());
            SendRejoin(from);
            return;
        }
        if (!JoinerWeaponsMatch(from, body, len)) {
            SendRejoin(from, true);
            return;
        }
        // Primero un lugar que trajo la partida cargada (punto de control grabado con ese jugador): lo retoma tal cual,
        // con su posicion, vida y armas. Si no, uno libre.
        bool restored = false;
        for (int i = 1; i < MAX_CLIENTS && !n; ++i)
            if (!g_remote[i].active && *(int*)(GClient(i) + GC_CONNECTED) == 2) n = i, restored = true;
        for (int i = 1; i < MAX_CLIENTS && !n; ++i)
            if (!g_remote[i].active && !*(int*)(GClient(i) + GC_CONNECTED)) n = i;
        if (!n) {
            Packet(M_FULL).Send(from);
            return;
        }
        if (!restored && !FreeSentients()) {
            if (!g_waitJoin.at) Log("host: el nivel tiene 32 soldados, el jugador %d entra cuando haya lugar", n + 1);
            g_waitJoin.from = from, g_waitJoin.len = len > MOD_PACKET ? MOD_PACKET : len, g_waitJoin.at = GetTickCount();
            memcpy(g_waitJoin.body, body, g_waitJoin.len);
            return;
        }
        g_waitJoin.at = 0;
        g_remote[n] = {true, from};
        g_joinedAt[n] = g_lastHeard[n] = GetTickCount();
        g_squadRuns[n] = 0;
        memset(g_dobjSig[n], 0xff, sizeof g_dobjSig[n]);  // la primera vez va todo, incluso "sin DObj"
        memset(g_entKnown[n], 0, sizeof g_entKnown[n]);
        g_modelsSent[n] = 0;  // la tabla de modelos va con el primer snapshot
        memset(g_remoteModel[n], 0, sizeof g_remoteModel[n]);  // la del remoto llega despues (JoinerSendModels)
        *(uint8_t**)(Client(n) + CL_GENTITY) = Entity(n);
        *(int*)(GClient(n) + PS_CLIENTNUM) = n;  // el SP lo deja en 0: el cliente remoto se tomaria por el host
        float* o = (float*)(GClient(n) + PS_ORIGIN);
        if (restored) {
            Log("host: %s:%d retoma al jugador %d de la partida cargada en %.0f %.0f %.0f", inet_ntoa(from.sin_addr),
                ntohs(from.sin_port), n + 1, o[0], o[1], o[2]);
            Status("Player %d is back.", n + 1);
            Packet p(M_ACCEPT);
            p.Put<int>(n);
            p.Send(from);
            return;
        }
        *(uint8_t**)(Entity(n) + GE_CLIENT) = GClient(n);  // G_FreeEntity lo borra si el lugar quedo vacio
        // ClientConnect empieza con la init de caminos de la IA (call 0x516bc0), pensada para el inicio del nivel: a
        // mitad de partida deja una lista circular y el juego se cuelga (igual que en CoD1). Se saltea.
        if (!memcmp((void*)PATH_INIT_CALL, PATH_INIT_BYTES, 5)) hook::Write(PATH_INIT_CALL, "\x0F\x1F\x44\x00\x00", 5);
        ClientConnect(n);
        RestorePathInit();
        ClientBegin(n);
        *(int*)(GClient(n) + PS_CLIENTNUM) = n;
        CopyLoadout(n);
        // aparece donde esta el host (el punto de inicio del mapa puede quedar lejos o fuera de la zona de juego)
        memcpy(o, GClient(0) + PS_ORIGIN, 12);
        memset(GClient(n) + 0x20, 0, 12);  // velocidad
        *(int*)(Entity(n) + GE_MAXHEALTH) = *(int*)(Entity(0) + GE_MAXHEALTH);  // el SP solo se la pone al jugador 1
        SetHealth(n, *(int*)(Entity(n) + GE_MAXHEALTH));
        g_downed[n] = false;
        Log("host: %s:%d entra como jugador %d en %.0f %.0f %.0f", inet_ntoa(from.sin_addr), ntohs(from.sin_port), n + 1,
            o[0], o[1], o[2]);
        Status("Player %d joined.", n + 1);
    }
    Packet p(M_ACCEPT);
    p.Put<int>(n);
    p.Send(from);
}

// cada frame: con un pedido esperando, entra apenas hay lugar (los soldados nuevos lo ocupan enseguida)
void HostWaitingJoin()
{
    if (!g_waitJoin.at || !FreeSentients()) return;
    bool fresh = GetTickCount() - g_waitJoin.at < 3000;  // el que se une repite el pedido cada segundo
    g_waitJoin.at = 0;
    if (fresh) HostJoin(g_waitJoin.from, g_waitJoin.body, g_waitJoin.len);
}

void ApplyRide(int n);

void HostUsercmd(const sockaddr_in& from, const uint8_t* cmd, int len)
{
    bool known = false;
    for (int n = 1; n < MAX_CLIENTS; ++n) known |= g_remote[n].active && SameAddr(g_remote[n].addr, from);
    if (!known) {  // el host cargo una partida o cambio de nivel: los remotos entran de nuevo
        SendRejoin(from);
        return;
    }
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!g_remote[n].active || !SameAddr(g_remote[n].addr, from)) continue;
        if (len < USERCMD_SIZE || *(int*)(GClient(n) + GC_CONNECTED) != 2) return;
        memcpy(Client(n) + CL_LASTUSERCMD, cmd, USERCMD_SIZE);
        // ps.commandTime del nivel anterior (cambio de nivel o reiniciarlo): el juego descarta los usercmds con hora
        // menor y el remoto no se podia mover hasta reconectarse (demolition, issue #13)
        int& commandTime = *(int*)GClient(n);
        if (commandTime - *(const int*)cmd > 1000) {
            Log("host: jugador %d con la hora de otro nivel (%d, usercmd %d): se corrige", n + 1, commandTime,
                *(const int*)cmd);
            commandTime = *(const int*)cmd - 50;
        }
        if (g_downed[n]) DownedCmd(Client(n) + CL_LASTUSERCMD);
        ClientThink(n);
        ApplyRide(n);  // en un vehiculo: su lugar sobre el
        static DWORD lastLog;
        static int count;
        ++count;
        if (GetTickCount() - lastLog > 2000) {
            lastLog = GetTickCount();
            Log("host: %d usercmds del jugador %d (cmd hora %d, ps commandTime %d, botones %x, adelante %d)", count, n + 1,
                *(const int*)cmd, *(int*)GClient(n), *(const int*)(cmd + 4), (int)(int8_t)cmd[0x18]);
            count = 0;
        }
        return;
    }
}

// Alcanzar al host (como en CoD1): un remoto a mas de CATCHUP_DIST durante CATCHUP_MS aparece en el rastro del host,
// los ultimos lugares donde piso (ps+0x60 groundEntityNum != 0x7ff), uno cada 32 unidades. Tambien cubre el inicio de
// niveles como moscow, donde el punto de inicio queda encerrado y el script sube al host a un camion.
constexpr float CATCHUP_DIST = 2000;  // como CoD1 (con 800 y 5 s traia de vuelta a los que se adelantaban, issue #13)
constexpr DWORD CATCHUP_MS = 10000;
constexpr float FOLLOW_DIST = 400;  // el host salto mas que esto en un frame: lo movio el script (como CoD1)
constexpr int TRAIL = 40, PS_GROUNDENT = 0x60, GE_CURRENT_ORIGIN = 0xdc;
float g_trail[TRAIL][3];
int g_trailCount, g_trailNext;
DWORD g_farSince[MAX_CLIENTS];

float Dist2(const float* a, const float* b)
{
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}

// ---------- vehiculos ----------
// En los viajes (camion, lancha) y en los tanques que maneja el jugador, el script engancha al jugador 1 al vehiculo
// (gentity +0x1c8 -> tagInfo, +0 el padre). Los remotos se enganchan al mismo vehiculo como playerlinktodelta
// (0x4eda80): G_EntLinkTo (0x4d6540: EBX = entidad; padre, tag) y 0x4d6ca0 (entidad, 0). Enganchado, el juego no les
// aplica fisica, pero a un jugador lo pone siempre en el punto del vehiculo (0x4d6ec0, desde ClientEndFrame): su lugar
// (atras del host, a un costado) se guarda respecto del vehiculo y se vuelve a poner despues. Cuando el host se
// suelta, se sueltan (unlink 0x4ede30 -> G_EntUnlink 0x4d6720, EAX = entidad).
constexpr int GE_TAGINFO = 0x1c8, GE_ANGLES = 0xe8, GC_LINKCLAMP = 0x8694, GC_LINKFLAG = 0x8698;
constexpr uint32_t PMF_LINKVIEW = 0x10000000;
uint8_t* g_rideParent[MAX_CLIENTS];
float g_rideOffset[MAX_CLIENTS][3];  // adelante, derecha, arriba del vehiculo

void AngleAxis(const float* angles, float* f, float* r, float* u)  // AngleVectors de Quake 3
{
    const float k = 3.14159265f / 180;
    float sp = sinf(angles[0] * k), cp = cosf(angles[0] * k), sy = sinf(angles[1] * k), cy = cosf(angles[1] * k),
          sr = sinf(angles[2] * k), cr = cosf(angles[2] * k);
    f[0] = cp * cy, f[1] = cp * sy, f[2] = -sp;
    r[0] = -sr * sp * cy + cr * sy, r[1] = -sr * sp * sy - cr * cy, r[2] = -sr * cp;
    u[0] = cr * sp * cy + sr * sy, u[1] = cr * sp * sy - sr * cy, u[2] = cr * cp;
}

extern bool g_rideFollow[MAX_CLIENTS], g_hostCarried;
// pone al remoto n en su lugar sobre el vehiculo (posicion del jugador, de la entidad y del estado que se manda)
void ApplyRide(int n)
{
    uint8_t* parent = g_rideParent[n];
    if (!parent) return;
    float f[3], r[3], u[3], pos[3];
    AngleAxis((const float*)(parent + GE_ANGLES), f, r, u);
    const float* o = (const float*)(parent + GE_CURRENT_ORIGIN);
    const float* d = g_rideOffset[n];
    for (int i = 0; i < 3; ++i) pos[i] = o[i] + f[i] * d[0] + r[i] * d[1] + u[i] * d[2];
    if (g_rideFollow[n]) memcpy(pos, GClient(0) + PS_ORIGIN, 12);
    memcpy(GClient(n) + PS_ORIGIN, pos, 12);
    memset(GClient(n) + PS_VELOCITY, 0, 12);
    memcpy(Entity(n) + GE_CURRENT_ORIGIN, pos, 12);
    memcpy(Entity(n) + 0x20, pos, 12);  // es.pos.trBase
}

uint8_t* LinkParent(int n)
{
    uint8_t* ti = *(uint8_t**)(Entity(n) + GE_TAGINFO);
    return ti ? *(uint8_t**)ti : nullptr;
}

void ClearLinkView(int n)  // lo que limpian playerlinktodelta y unlink en el gclient
{
    *(float*)(GClient(n) + GC_LINKCLAMP) = 0;
    GClient(n)[GC_LINKFLAG] = 0;
    *(uint32_t*)(GClient(n) + PS_PMFLAGS) &= ~PMF_LINKVIEW;
}

void Unlink(int n)
{
    uint8_t* ent = Entity(n);
    asm volatile("call *%1" : "+a"(ent) : "r"((uintptr_t)0x4d6720) : "ecx", "edx", "memory");
    ClearLinkView(n);
}

bool LinkTo(int n, uint8_t* parent)
{
    ClearLinkView(n);
    uint8_t* ent = Entity(n);
    int ok;
    asm volatile("push $0\n\tpush %2\n\tcall *%3\n\tadd $8, %%esp"
                 : "=a"(ok), "+b"(ent) : "r"(parent), "r"((uintptr_t)0x4d6540) : "ecx", "edx", "memory");
    if (!ok) return false;
    ((void(__cdecl*)(uint8_t*, int))0x4d6ca0)(Entity(n), 0);
    return true;
}

// Armas fijas que el juego usa como vehiculo (la flak 88 de decoytown, "german_artillery_flak88"): el remoto no se sube
// con el host, como en CoD1/UO (issue #28)
const char* ClientModelName(uint8_t* ent)  // primer modelo de la entidad
{
    uint8_t* d = ClientDObj((int)(ent - (uint8_t*)G_ENTITIES) / GENTITY_SIZE);
    return d && d[0x18] ? ModelName(*(void**)(d + 0x1c)) : "";
}
bool FixedGun(uint8_t* ent)
{
    const char* name = ClientModelName(ent);
    return strstr(name, "artillery") || strstr(name, "flak") || strstr(name, "turret");
}

constexpr int GE_INUSE = 0xa4;  // r.inUse (como lo mira getent, 0x4fa0e0)
// Clase de una entidad (ent+0x118, numero de string de los scripts: el campo que busca G_Find en 0x4d7850)
const char* ClassName(const uint8_t* ent)
{
    uint16_t c = *(const uint16_t*)(ent + 0x118);
    return c ? (const char*)(*(uintptr_t*)SL_STRINGS + 4 + c * 8) : "";
}

// Lo que lleva al host: la entidad a la que esta enganchado (linkto, playerlinkto...) o el vehiculo que maneja (useby:
// el blindado de toujane_ride, vehiculo +0xf4 = quien lo usa). follow = no es un vehiculo sino algo con lo que el script
// mueve al host: el script_origin de la cuerda de duhoc_assault o el de la bajada del tanque de toujane, o el modelo
// animado de una explosion (el host sigue un hueso y la entidad no se mueve). Ahi el remoto va en el lugar exacto del
// host: 45 unidades atras del host en la cuerda es adentro del acantilado, y atado al modelo animado quedaba clavado
// donde empezo la animacion (issues #30 y #33).
uint8_t* HostCarrier(bool* follow)
{
    uint8_t* parent = LinkParent(0);
    *follow = false;
    if (!parent) {
        for (int e = MAX_CLIENTS; e < MAX_ENTS && !parent; ++e) {
            uint8_t* v = Entity(e);
            if (v[GE_INUSE] && *(int*)(v + 0xf4) == 0 && !strcmp(ClassName(v), "script_vehicle")) parent = v;
        }
        return parent && !FixedGun(parent) ? parent : nullptr;
    }
    if (FixedGun(parent)) return nullptr;
    *follow = strcmp(ClassName(parent), "script_vehicle") && !strstr(ClientModelName(parent), "vehicle");
    return parent;
}

DWORD g_rideOff[MAX_CLIENTS];    // cuando se lo solto del vehiculo
DWORD g_rideDrop[MAX_CLIENTS];   // el host se bajo: el remoto baja a su lado cuando el host pisa
bool g_rideFollow[MAX_CLIENTS];  // va en el lugar exacto del host (ver HostCarrier)
bool g_hostCarried;              // algo lleva al host en este frame

void HostRides()
{
    bool follow;
    uint8_t* parent = HostCarrier(&follow);
    g_hostCarried = parent;
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!g_remote[n].active || *(int*)(GClient(n) + GC_CONNECTED) != 2) {
            g_rideParent[n] = nullptr;
            g_rideDrop[n] = 0;
            continue;
        }
        uint8_t* mine = LinkParent(n);
        if (parent) {
            g_rideDrop[n] = 0;
            if (mine != parent || g_rideParent[n] != parent) {
                if (mine) Unlink(n);
                float spot[3];
                memcpy(spot, GClient(0) + PS_ORIGIN, 12);
                if (!follow) {  // sobre el vehiculo, atras del host y a un costado (segun hacia donde mira el vehiculo)
                    float yaw = *(float*)(parent + GE_ANGLES + 4) * 3.14159265f / 180;
                    float side = (n == 2 ? -1.0f : 1.0f) * (n == 3 ? 50.0f : 25.0f), back = -45;
                    spot[0] += back * cosf(yaw) - side * sinf(yaw);
                    spot[1] += back * sinf(yaw) + side * cosf(yaw);
                }
                float f[3], r[3], u[3], rel[3];
                AngleAxis((const float*)(parent + GE_ANGLES), f, r, u);
                for (int i = 0; i < 3; ++i) rel[i] = spot[i] - ((const float*)(parent + GE_CURRENT_ORIGIN))[i];
                g_rideOffset[n][0] = rel[0] * f[0] + rel[1] * f[1] + rel[2] * f[2];
                g_rideOffset[n][1] = rel[0] * r[0] + rel[1] * r[1] + rel[2] * r[2];
                g_rideOffset[n][2] = rel[0] * u[0] + rel[1] * u[1] + rel[2] * u[2];
                memcpy(Entity(n) + GE_CURRENT_ORIGIN, spot, 12);
                bool ok = LinkTo(n, parent), first = g_rideParent[n] != parent;
                g_rideParent[n] = parent;
                g_rideFollow[n] = follow;
                if (first)
                    Log("jugador %d: %s %d (%s, %s)%s", n + 1, follow ? "va con el host, que lo mueve" : "enganchado al vehiculo",
                        (int)(parent - (uint8_t*)G_ENTITIES) / GENTITY_SIZE, ClassName(parent), ClientModelName(parent),
                        ok ? "" : ", sin enganche");
            }
            ApplyRide(n);
            continue;
        }
        // El host quedo suelto. El script suele borrar en el acto lo que lo llevaba, y el juego ya solto al remoto
        // (mine nulo): cuenta igual. Sin bajarlo quedaba donde iba, arriba del vehiculo o adentro del acantilado.
        if (g_rideParent[n]) {
            if (mine == g_rideParent[n]) Unlink(n);
            g_rideParent[n] = nullptr;
            g_rideFollow[n] = false;
            g_rideOff[n] = g_rideDrop[n] = GetTickCount();
            Log("jugador %d: se suelta del vehiculo", n + 1);
        }
        // va donde quedo el host en cuanto este pisa (los jugadores no chocan entre ellos), o a los 1,5 s
        if (g_rideDrop[n] && !LinkParent(n) &&
            (*(int*)(GClient(0) + PS_GROUNDENT) != 0x7ff || GetTickCount() - g_rideDrop[n] > 1500)) {
            g_rideDrop[n] = 0;
            const float* host = (const float*)(GClient(0) + PS_ORIGIN);
            memcpy(GClient(n) + PS_ORIGIN, host, 12);
            memset(GClient(n) + PS_VELOCITY, 0, 12);
            memcpy(Entity(n) + GE_CURRENT_ORIGIN, host, 12);
            memcpy(Entity(n) + 0x20, host, 12);  // es.pos.trBase
            Log("jugador %d: baja junto al host (%.0f %.0f %.0f)", n + 1, host[0], host[1], host[2]);
        }
    }
}

// Remoto sin ninguna arma mientras el host tiene: entro cuando el script tenia al host desarmado (la lancha de
// duhoc_assault, takeallweapons) y las armas que da despues son solo para level.player. Recibe el equipo del host, con
// 1 s sin cambios (el script las da de a una), y su cliente elige el arma con el mismo aviso que al levantar una.
void HostArmRemotes()
{
    static uint8_t was[16];
    static DWORD since;
    const uint8_t* bits = GClient(0) + 0x518;  // un bit por arma (ver Cmd_Weapons)
    if (memcmp(was, bits, 16)) memcpy(was, bits, 16), since = GetTickCount();
    int weapon = *(int*)(GClient(0) + PS_WEAPON);
    if (!weapon || g_hostCarried || g_downed[0] || GetTickCount() - since < 1000) return;
    static const uint8_t none[16] = {};
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!g_remote[n].active || *(int*)(GClient(n) + GC_CONNECTED) != 2 || g_downed[n]) continue;
        if (memcmp(GClient(n) + 0x518, none, 16)) continue;
        CopyLoadout(n);
        int w = weapon, who = n;
        asm volatile("call *%2" : "+a"(w), "+S"(who) : "r"((uintptr_t)0x532060) : "ecx", "edx", "memory");  // "sw %i"
        Log("jugador %d: no tenia armas, recibe las del host (%d en la mano)", n + 1, weapon);
    }
}

void HostCatchUp()
{
    const float* host = (const float*)(GClient(0) + PS_ORIGIN);
    bool hostLinked = LinkParent(0) || g_hostCarried;
    // el script movio al host de golpe (moscow: del punto de inicio al camion, ~575 unidades, despues del clic): los
    // remotos quedaban encerrados en el punto de inicio. Lo siguen en cuanto el host pisa o queda quieto 1 s (CoD1)
    static float prevHost[3];
    static DWORD stillSince;
    static bool follow[MAX_CLIENTS];
    bool jumped = !hostLinked && Dist2(prevHost, host) > FOLLOW_DIST * FOLLOW_DIST;
    if (jumped) g_trailCount = 0;
    if (Dist2(prevHost, host) > 4 * 4) stillSince = GetTickCount();
    memcpy(prevHost, host, 12);
    bool hostGround = *(int*)(GClient(0) + PS_GROUNDENT) != 0x7ff;
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        float* o = (float*)(GClient(n) + PS_ORIGIN);
        bool free = g_remote[n].active && *(int*)(GClient(n) + GC_CONNECTED) == 2 && !g_downed[n] && !LinkParent(n);
        if (jumped) follow[n] = free;
        if (!free || hostLinked) follow[n] = false;
        if (!follow[n] || !(hostGround || GetTickCount() - stillSince >= 1000)) continue;
        follow[n] = false;
        if (Dist2(o, host) <= FOLLOW_DIST * FOLLOW_DIST) continue;
        Log("jugador %d: el host se movio de golpe, aparece en su lugar (%.0f %.0f %.0f)", n + 1, host[0], host[1],
            host[2]);
        memcpy(o, host, 12);
        memset(GClient(n) + PS_VELOCITY, 0, 12);
        memcpy(Entity(n) + GE_CURRENT_ORIGIN, host, 12);
        g_farSince[n] = 0;
    }
    // Solo lugares donde el host pisa el mundo (0x7fe), sin enganche: en pointe du hoc el remoto aparecio en un punto de
    // la cuerda o del borde del acantilado y cayo debajo del mapa (issue #33)
    bool hostOnWorld = *(int*)(GClient(0) + PS_GROUNDENT) == 0x7fe && !hostLinked;
    const float* last = g_trailCount ? g_trail[(g_trailNext - 1 + TRAIL) % TRAIL] : nullptr;
    if (hostOnWorld && (!last || Dist2(last, host) > 32 * 32)) {
        memcpy(g_trail[g_trailNext], host, 12);
        g_trailNext = (g_trailNext + 1) % TRAIL;
        g_trailCount += g_trailCount < TRAIL;
    }
    DWORD now = GetTickCount();
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        float* o = (float*)(GClient(n) + PS_ORIGIN);
        // recien entrado (20 s): el script del inicio del nivel suele mover al host enseguida (un salto grande); se lo
        // sigue antes. Con 300 unidades traia de vuelta al que caminaba un poco al empezar.
        bool fresh = now - g_joinedAt[n] < 20000;
        float dist = fresh ? 1000 : CATCHUP_DIST;
        DWORD wait = fresh ? 1000 : CATCHUP_MS;
        if (!g_remote[n].active || *(int*)(GClient(n) + GC_CONNECTED) != 2 || Dist2(o, host) < dist * dist ||
            LinkParent(n)) {  // enganchado a un vehiculo: viaja con el
            g_farSince[n] = 0;
            continue;
        }
        if (!g_farSince[n]) g_farSince[n] = now;
        if (now - g_farSince[n] < wait || !hostOnWorld) continue;  // con el host en la cuerda o en el aire, se espera
        // el mas nuevo cerca del host sin quedar encima; si no hay, en el lugar del host (los jugadores se atraviesan)
        const float* spot = host;
        for (int k = 1; k <= g_trailCount; ++k) {
            const float* p = g_trail[(g_trailNext - k + TRAIL) % TRAIL];
            float d2 = Dist2(p, host);
            if (d2 > 48 * 48 && d2 < 200 * 200) {
                spot = p;
                break;
            }
        }
        Log("host: jugador %d lejos del host, aparece en su rastro (%.0f %.0f %.0f)", n + 1, spot[0], spot[1], spot[2]);
        memcpy(o, spot, 12);
        memset(GClient(n) + PS_VELOCITY, 0, 12);
        memcpy(Entity(n) + GE_CURRENT_ORIGIN, spot, 12);
        g_farSince[n] = 0;
    }
}

// Un jugador de la partida cargada que no vuelve en 90 s se saca (si no, queda su cuerpo quieto en el mapa)
constexpr DWORD GHOST_MS = 90000;  // el que se une recarga el mapa para volver
constexpr uintptr_t G_FREE_ENTITY = 0x4d7c30;  // cdecl (gentity)
// Sentients (a quien apuntan los soldados): level.sentients (0x1c60518), 33 de 0x44 bytes, +0 entidad, +0x3e en uso;
// Sentient_Free 0x514d50 (cdecl) los suelta. G_FreeEntity suelta el de ent+0x104, pero tras cargar una partida y volver
// a entrar el remoto puede quedar con otro en uso apuntando a su entidad: un soldado que lo tenia de enemigo leia la
// entidad ya borrada y el host se caia (0x4e8b76, ent->client nulo).
constexpr uintptr_t SENTIENT_FREE = 0x514d50;
void FreeSentientsOf(int n)  // los que siguen en uso apuntando a la entidad n, que ya esta libre
{
    uint8_t* sentients = *(uint8_t**)LEVEL_SENTIENTS;
    for (int i = 0; i < 33; ++i) {
        uint8_t* s = sentients + i * 0x44;
        if (!s[0x3e] || *(uint8_t**)s != Entity(n)) continue;
        Log("host: el sentient %d seguia apuntando al jugador %d: se suelta", i, n + 1);
        ((void(__cdecl*)(uint8_t*))SENTIENT_FREE)(s);
        s[0x3e] = 0;
    }
}

// Lo que los scripts le ponen a level.player para la IA, en su sentient (ent+0x104; campos de 0x570f48: +8 threatbias,
// +0xc ignoreme): en decoytown el jugador va en el camion con ignoreme y los soldados no le tiran; al remoto, al lado, lo
// mataban en segundos (issue #28). Los remotos llevan lo mismo que el host.
constexpr int GE_SENTIENT = 0x104, SENT_THREATBIAS = 8, SENT_IGNOREME = 0xc;
void HostMirrorSentients()
{
    const uint8_t* host = *(uint8_t**)(Entity(0) + GE_SENTIENT);
    if (!host) return;
    static uint8_t lastIgnore[MAX_CLIENTS];
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        uint8_t* s = g_remote[n].active && PlayerIn(n) ? *(uint8_t**)(Entity(n) + GE_SENTIENT) : nullptr;
        if (!s || s == host) continue;
        *(int*)(s + SENT_THREATBIAS) = *(const int*)(host + SENT_THREATBIAS);
        // recien entrado todavia no tiene .squad (HostSquads): con un soldado que lo eligiera de enemigo, battlechatter.gsc
        // cortaba con "undefined is not a field object" (issue #34)
        // en un vehiculo que maneja el host tampoco: el blanco es el que maneja, como en el SP (issue #36)
        uint8_t ignore = host[SENT_IGNOREME] || (g_squadHandle && !g_squadRuns[n]) || HostDrives(n);
        s[SENT_IGNOREME] = ignore;
        if (lastIgnore[n] != ignore) lastIgnore[n] = ignore, Log("jugador %d: la IA lo ignora %d", n + 1, ignore);
    }
}

void HostOrphanGuns();
void FreePlayerEntity(int n)
{
    HostOrphanGuns();  // antes de borrarlo: G_FreeEntity le saca el usuario al arma fija pero la deja marcada en uso
    ((void(__cdecl*)(uint8_t*))G_FREE_ENTITY)(Entity(n));
    *(int*)(GClient(n) + GC_CONNECTED) = 0;
    *(uint8_t**)(Client(n) + CL_GENTITY) = nullptr;
    FreeSentientsOf(n);
}

void HostDropGhosts()
{
    if (GetTickCount() - g_levelStart < GHOST_MS) return;
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (g_remote[n].active || *(int*)(GClient(n) + GC_CONNECTED) != 2) continue;
        Log("host: el jugador %d de la partida cargada no volvio, se saca", n + 1);
        g_downed[n] = false;
        FreePlayerEntity(n);
    }
}

// el remoto se fue (coop2leave), dejo de responder o el host deja de crear partida
void DropRemote(int n, const char* why)
{
    Log("host: jugador %d fuera (%s)", n + 1, why);
    g_remote[n].active = false;
    g_lobby.Remove(g_remote[n].addr);
    g_lobbyDirty = true;
    g_downed[n] = false;
    g_rideParent[n] = nullptr;
    if (*(int*)(GClient(n) + GC_CONNECTED) == 2) FreePlayerEntity(n);
    char text[64];
    snprintf(text, sizeof text, "^3Player %d left", n + 1);
    Announce(false, text);
    if (g_downed[0] && !AnyRemote()) {  // el host caido se quedo solo: nadie lo puede levantar
        int max = *(int*)(Entity(0) + GE_MAXHEALTH);
        SetHealth(0, max > 1 ? max / 2 : 50);
        SetDowned(0, false);
    }
}

void HostTimeouts()
{
    DWORD now = GetTickCount();
    for (int n = 1; n < MAX_CLIENTS; ++n)
        if (g_remote[n].active && now - g_lastHeard[n] > REMOTE_TIMEOUT) DropRemote(n, "no responde");
}

// Torreta en uso: el juego le prende 0x20000 en eFlags (+0x10) al subir (0x511744) y guarda en +0xf4 quien la usa (0x7ff
// sin nadie). El cliente dibuja encima de todo las torretas (eType 12 y 13) con esa marca (0x4ac821, renderfx 0x10), como
// el arma propia en primera persona: el host veia a traves de las paredes la flak que usaba el remoto (issue #28). El
// estado que copia cada cliente (el del host en 0x4a4330, el de los remotos en HostSendEntities) sale sin la marca en las
// torretas que usa otro jugador.
constexpr int ENT_EFLAGS = 0x10, ENT_TURRET_USER = 0xf4;
constexpr uint32_t EF_TURRET_IN_USE = 0x20000;
int HideOthersTurrets(int viewer, uint8_t** hidden, int max)
{
    int count = 0, num = *(int*)LEVEL_NUM_ENTITIES;
    for (int e = MAX_CLIENTS; e < num && count < max; ++e) {
        uint8_t* ent = Entity(e);
        uint32_t& flags = *(uint32_t*)(ent + ENT_EFLAGS);
        int user = *(int*)(ent + ENT_TURRET_USER);
        if ((ent[0] != 12 && ent[0] != 13) || !(flags & EF_TURRET_IN_USE) || user < 0 || user >= MAX_CLIENTS || user == viewer)
            continue;
        flags &= ~EF_TURRET_IN_USE;
        hidden[count++] = ent;
    }
    return count;
}
void ShowTurrets(uint8_t** hidden, int& count)
{
    while (count > 0) *(uint32_t*)(hidden[--count] + ENT_EFLAGS) |= EF_TURRET_IN_USE;
}
// Arma fija que quedo a nombre de un remoto que ya no la usa: se grabo el punto de control con el remoto disparando y al
// cargarlo entra de nuevo, desde cero; o se fue de la partida. A la torreta la atiende y la suelta el frame del jugador que
// la usa (0x4e7f90): sin el quedaba ocupada y con el sonido de disparo para siempre (issue #37). Se suelta como 0x51b3d0
// (torreta: datos en +0x10c, jugador con 0x300 en eFlags) y 0x511780 (vehiculo que se usa como arma, la flak 88: datos en
// +0x108, 0x60000), sin mover al jugador.
constexpr int GC_EFLAGS = 0x7c, GC_VIEWLOCKED = 0x564, GC_VIEWLOCKED_ENT = 0x568, GE_ACTIVE = 0x112, GE_LOOPSOUND = 6;
void HostOrphanGuns()
{
    for (int e = MAX_CLIENTS, num = *(int*)LEVEL_NUM_ENTITIES; e < num; ++e) {
        uint8_t* gun = Entity(e);
        int n = *(int*)(gun + ENT_TURRET_USER);
        if (!gun[GE_INUSE] || n < 1 || n >= MAX_CLIENTS) continue;
        bool vehicle = !strcmp(ClassName(gun), "script_vehicle");
        if (!vehicle && strcmp(ClassName(gun), "misc_turret") && strcmp(ClassName(gun), "misc_mg42"))
            continue;  // en lo que tiran los jugadores +0xf4 es el dueno
        uint8_t* info = *(uint8_t**)(gun + (vehicle ? 0x108 : 0x10c));
        if (!info || (!vehicle && gun[GE_ACTIVE] != 1)) continue;
        uint8_t* gc = GClient(n);
        uint32_t mark = vehicle ? 0x60000 : 0x300;
        bool his = *(int*)(gc + GC_VIEWLOCKED_ENT) == e;
        if (PlayerIn(n) && his && (*(uint32_t*)(gc + GC_EFLAGS) & mark)) continue;
        *(int*)(gun + ENT_TURRET_USER) = 0x7ff;
        if (vehicle) {
            *(uint32_t*)(gun + ENT_EFLAGS) &= ~EF_TURRET_IN_USE;
            *(uint32_t*)(info + 0x174) &= ~1u;
        } else {
            gun[GE_ACTIVE] = 0;
            *(uint16_t*)(gun + GE_LOOPSOUND) = 0;
            *(int*)(info + 0x6c) = 0;
            *(int*)(info + 0x68) = -1;
            *(uint32_t*)(info + 8) &= ~0x800u;
        }
        if (his) {  // el lugar guardado sigue creyendo que la usa
            *(uint32_t*)(gc + GC_EFLAGS) &= ~(vehicle ? 0xe0000u : 0x300u);
            *(int*)(gc + GC_VIEWLOCKED) = 0;
            *(int*)(gc + GC_VIEWLOCKED_ENT) = 0x7ff;
            if (vehicle) *(int*)(Entity(n) + ENT_TURRET_USER) = 0x7ff;
            else Entity(n)[GE_ACTIVE] = 0;
        }
        Log("host: el arma fija %d seguia a nombre del jugador %d, que no la usa: queda libre", e, n + 1);
    }
}

uint8_t* g_hostHiddenTurrets[16];  // las del snapshot local del host (las vuelve Cod2_AfterSnapshot)
int g_hostHiddenCount;

void HostSendSnapshots()
{
    HostTimeouts();
    HostDropGhosts();
    HostOrphanGuns();
    HostRides();
    HostCatchUp();
    HostArmRemotes();
    static DWORD lastLog;
    bool log = GetTickCount() - lastLog > 2000;
    if (log) lastLog = GetTickCount();
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!g_remote[n].active || *(int*)(GClient(n) + GC_CONNECTED) != 2) continue;
        uint8_t* cl = Client(n);
        *(int*)(GClient(n) + PS_CLIENTNUM) = n;
        RemoteHealthOverlay(n);
        static uint8_t data[SNAP_MAX];
        Msg m{0, data, SNAP_MAX, 0, 0, 0};
        int& viewModel = *(int*)(GClient(n) + PS_VIEWMODEL);
        int hostViewModel = viewModel, remoteViewModel = RemoteModelIndex(n, viewModel);
        if (remoteViewModel > 0) viewModel = remoteViewModel;
        uint8_t* a = cl;
        asm volatile("call *%1" : "+a"(a) : "r"(SV_BUILD_SNAPSHOT) : "ecx", "edx", "memory");
        Msg* pm = &m;
        uint8_t *d = cl, *c = data;
        asm volatile("call *%3" : "+S"(pm), "+d"(d), "+c"(c) : "r"(SV_WRITE_SNAPSHOT) : "eax", "memory");
        viewModel = hostViewModel;
        if (m.overflowed || m.cursize >= SNAP_MAX) {
            Log("host: snapshot del jugador %d desbordado", n + 1);
            continue;
        }
        data[m.cursize++] = 4;  // svc_EOF
        Packet p(M_SNAP);
        int blockLen = g_blockSends > 0 ? BLOCK_SIZE : 0;
        p.Put(blockLen);
        if (blockLen) p.Put(g_block, BLOCK_SIZE);
        p.Put(m.cursize);
        p.Put(data, m.cursize);
        p.Send(g_remote[n].addr);
        HostSendModels(n);
        uint8_t* hidden[16];  // el que se une copia el estado de las entidades que le manda HostSendEntities
        int hiddenCount = HideOthersTurrets(n, hidden, 16);
        HostSendEntities(n);
        ShowTurrets(hidden, hiddenCount);
        HostSendDObjs(n);
        if (log) {
            const float* o = (const float*)(GClient(n) + 0x14);
            Log("host: jugador %d en %.0f %.0f %.0f, snapshot %d bytes", n + 1, o[0], o[1], o[2], m.cursize);
        }
    }
    if (g_blockSends > 0) --g_blockSends;
}

// ---------- joiner ----------
void JoinerSendJoin()
{
    Packet p(M_JOIN);
    const char* map = LevelMap();
    p.Put(map, (int)strlen(map) + 1);
    char name[lobby::NAME];  // para la lista del lobby
    MyName(name);
    p.Put(name, (int)strlen(name) + 1);
    int count = *(int*)WEAPON_COUNT;  // su tabla de armas, en orden (ver JoinerWeaponsMatch)
    for (int i = 1; i <= count && i < MAX_WEAPONS; ++i) {
        const uint8_t* def = ((const uint8_t**)WEAPON_DEFS)[i];
        const char* w = def ? *(const char* const*)def : "";
        int l = (int)strnlen(w, 63);
        if (p.len + l + 1 > MOD_PACKET) break;
        p.Put(w, l);
        p.Put<uint8_t>(0);
    }
    p.Send(g_host);
    g_lastJoinTry = GetTickCount();
}

void JoinerSnapshot(const uint8_t* p, int len)
{
    if (len < 4) return;
    int blockLen = *(const int*)p;
    p += 4, len -= 4;
    if (blockLen) {
        if (blockLen != BLOCK_SIZE || len < BLOCK_SIZE) return;
        int seq = *(const int*)(p + 4);
        if (seq != g_rxBlockSeq) {  // el host repite el bloque en 3 snapshots
            memcpy(g_rxBlock, p, BLOCK_SIZE);
            g_rxBlockSeq = seq;
            g_rxBlockNew = true;
        }
        p += BLOCK_SIZE, len -= BLOCK_SIZE;
    }
    if (len < 4) return;
    int snapLen = *(const int*)p;
    if (snapLen <= 0 || snapLen > SNAP_MAX || snapLen > len - 4) return;
    memcpy(g_rxSnap, p + 4, snapLen);
    g_rxSnapLen = snapLen;
    g_rxSnapNew = true;
}

void JoinerLost(const char* why);

void Poll()
{
    if (g_sock == INVALID_SOCKET && !steam::up) return;
    static uint8_t buf[SNAP_MAX + BLOCK_SIZE + 64];
    for (;;) {
        sockaddr_in from;
        int fl = sizeof from;
        int len = g_sock != INVALID_SOCKET ? recvfrom(g_sock, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &fl) : -1;
        if (len < 5) {  // nada por UDP: lo que llego por Steam
            uint64_t id;
            if ((len = steam::Recv(buf, sizeof buf, &id)) < 5) break;
            from = steam::Addr(g_steamPeer, id);
        }
        if (*(uint32_t*)buf != MAGIC) continue;
        uint8_t type = buf[4];
        const uint8_t* body = buf + 5;
        int bodyLen = len - 5;
        if (g_role == HOST) {
            int who = 0;
            for (int n = 1; n < MAX_CLIENTS && !who; ++n)
                if (g_remote[n].active && SameAddr(g_remote[n].addr, from)) who = n;
            if (who) g_lastHeard[who] = GetTickCount();
            // en el menu (sin nivel) solo lo del lobby: un remoto que quedo de un nivel anterior sigue mandando M_CMD,
            // y atenderlo llamaria al servidor que ya se cerro
            bool level = *LevelMap();
            if (type == M_JOIN && level) HostJoin(from, body, bodyLen);
            else if (type == M_JOIN) HostLobbyJoin(from, body, bodyLen);
            else if (type == M_CMD && level) HostUsercmd(from, body, bodyLen);
            else if (type == M_MYMODELS && who && level) HostRemoteModels(who, body, bodyLen);
            else if (type == M_BYE && who && level) DropRemote(who, "se fue");
            else if (type == M_BYE) {
                if (who) g_remote[who].active = false;
                g_lobby.Remove(from);
                g_lobbyDirty = true;
            }
        } else if (g_role == JOINER && SameAddr(from, g_host)) {
            g_hostHeard = GetTickCount();
            if (type == M_BYE) {
                JoinerLost("The host stopped the co-op game.");
                break;
            }
            if (type == M_ACCEPT && bodyLen >= 4 && !g_joined) {
                g_joined = true;
                g_slot = *(const int*)body;
                // el nivel de aca queda congelado: sus DObj no se dibujan (se dibujan los del host) y sus arboles de
                // animacion ocupan la memoria de los scripts que necesitan los del host
                int freed = 0, trees = 0;
                for (int e = 0; e < MAX_ENTS; ++e) {
                    if (ClientDObj(e)) FreeClientDObj(e), ++freed;
                    uint8_t*& tree = *(uint8_t**)(Entity(e) + GE_TREE);  // queda en 0: G_FreeEntity no lo suelta de nuevo
                    if (Entity(e)[GE_INUSE] && tree) FreeTree(tree), tree = nullptr, ++trees;
                }
                g_staleLevel = true;
                memset(g_hostModel, 0, sizeof g_hostModel);  // la tabla del host llega de nuevo en cada nivel
                memset(g_hostModelSeen, 0, sizeof g_hostModelSeen);
                g_myModelsSent = 0;
                Log("joiner: el host me acepto como jugador %d (nivel local: %d DObj y %d arboles liberados)", g_slot + 1,
                    freed, trees);
                Status("Connected to the host as player %d.", g_slot + 1);
            } else if (type == M_REJOIN && !g_mapLoadSince && bodyLen > 1 && !buf[len - 1] &&
                       (g_joined || _stricmp((const char*)body, LevelMap()) || HostWeaponsDiffer(body, bodyLen))) {
                // El host cargo un punto de control o paso a otro nivel (su hora vuelve atras o empieza de nuevo y el
                // cliente de aca no acepta snapshots mas viejos que los que ya mostro), o este juego esta en otro mapa
                // o en el menu: se carga el mapa del host y, al terminar (G_InitGame), se vuelve a pedir entrar.
                g_joined = false;
                g_mapLoadSince = GetTickCount();  // si pidiera entrar ya, el host lo haria aparecer quieto durante la carga
                buf[len - 1] = 0;
                g_hostWeaponCount = 0;  // despues del mapa: las armas del host en orden
                for (const char* q = (const char*)body + strlen((const char*)body) + 1;
                     q < (const char*)buf + len && *q && g_hostWeaponCount < MAX_WEAPONS; q += strlen(q) + 1)
                    snprintf(g_hostWeapons[g_hostWeaponCount++], sizeof g_hostWeapons[0], "%s", q);
                char cmd[96];
                snprintf(cmd, sizeof cmd, "map %.63s\n", (const char*)body);
                Log("joiner: el host cargo otra partida (%s), cargo el mapa y vuelvo a entrar", (const char*)body);
                Status("Loading the host's mission (%s)...", (const char*)body);
                Cbuf_AddText(cmd);
            } else if (type == lobby::M_LOBBY) {
                JoinerLobby(body, bodyLen);
            } else if (type == M_FULL) {
                Status("The game is full (4 players).");
                g_role = NONE;
                ClearLobbyUi();
            } else if (type == M_SNAP && g_joined) {
                JoinerSnapshot(body, bodyLen);
            } else if (type == M_MODELS && g_joined) {
                JoinerApplyModels(body, bodyLen);
            } else if (type == M_HINTS && g_joined) {
                JoinerApplyConfigs(body, bodyLen, CS_HINTS, MAX_HINTS, "texto de ayuda");
            } else if (type == M_SOUNDS && g_joined) {
                JoinerApplyConfigs(body, bodyLen, CS_SOUNDS, MAX_SOUNDS, "sonido");
            } else if (type == M_FALLEN && g_joined && bodyLen == 1 + (int)sizeof g_fallen.pos) {
                g_fallen.mask = body[0];
                memcpy(g_fallen.pos, body + 1, sizeof g_fallen.pos);
                g_fallen.at = GetTickCount();
            } else if (type == M_DOBJ && g_joined) {
                JoinerApplyDObjs(body, bodyLen);
            } else if (type == M_ANIM && g_joined) {
                JoinerApplyAnims(body, bodyLen);
            } else if (type == M_ENTS && g_joined) {
                JoinerApplyEntities(body, bodyLen);
            }
        }
    }
}

// el que se une deja la partida: vuelve al menu si estaba en un nivel del host
void JoinerLost(const char* why)
{
    Log("joiner: fuera (%s)", why);
    ClearLobbyUi();
    bool inLevel = g_joined;
    g_role = NONE;
    g_joined = false;
    g_mapLoadSince = 0;
    Status("%s", why);
    if (inLevel) Cbuf_AddText("disconnect\n");
}

// Los comandos del host llevan la numeracion de su cliente local: bloque +4 el ultimo, +8 el anterior al bloque. El
// cliente de aca guarda el ultimo recibido (0x61569c) y el cgame el ultimo ejecutado (0xf5bd14), en un anillo de 256.
// Si no siguen a lo que llego antes (recien entra, el host volvio a un punto de control, se perdio un bloque), el cgame
// pedia numeros que nunca llegaron: "CL_GetServerCommand: a reliable command was cycled out" y vuelta al menu. Se
// sigue desde el anterior al bloque.
constexpr uintptr_t CL_CMD_SEQ = 0x61569c, CG_CMD_SEQ = 0xf5bd14;
void DeliverCommands(uint8_t* block)
{
    int seq = *(int*)(block + 4), prev = *(int*)(block + 8);
    int &clSeq = *(int*)CL_CMD_SEQ, &cgSeq = *(int*)CG_CMD_SEQ;
    if (clSeq < prev || clSeq > seq || cgSeq > seq || cgSeq <= seq - 256) {
        Log("joiner: comandos del host desde %d (aca iba en %d/%d)", prev + 1, clSeq, cgSeq);
        clSeq = cgSeq = prev;
    }
    uintptr_t f = CL_DELIVER_COMMANDS;
    asm volatile("call *%%eax" : "+b"(block), "+a"(f) : : "ecx", "edx", "esi", "edi", "memory");
}

void ParseSnapshot()
{
    // La hora del cliente (y la de sus usercmds) sale del reloj del servidor local (svs.time, 0x82243c). Con el
    // juego local congelado se lo lleva a la hora del host, que viene en el snapshot (svc_snapshot, int hora): si no,
    // el host descarta los usercmds por viejos.
    if (g_rxSnapLen > 5 && g_rxSnap[0] == 2) {
        int hostTime = *(const int*)(g_rxSnap + 1);
        int& svsTime = *(int*)0x82243c;
        if (hostTime - svsTime > 100 || svsTime - hostTime > 100) {
            Log("joiner: reloj local %d -> %d (hora del host)", svsTime, hostTime);
            svsTime = hostTime;
        }
    }
    Msg m{0, g_rxSnap, SNAP_MAX, g_rxSnapLen, 0, 0};
    Msg* pm = &m;
    int seq = (*(int*)(Client(0) + CL_MESSAGES))++;
    asm volatile("call *%2" : "+S"(pm), "+a"(seq) : "r"(CL_PARSE_MESSAGE) : "ecx", "edx", "edi", "memory");
}

// ---------- comandos ----------
void Cmd_Host()
{
    if (g_role == JOINER) return;
    if (!OpenSocket(PORT)) {
        Com_Printf("^1COOP: could not open UDP port %d\n", PORT);
        return;
    }
    if (g_role != HOST) g_lobby.Clear();
    g_role = HOST;
    g_lobbyDirty = true;
    Log("host: esperando jugadores en el puerto %d", PORT);
    Status("Hosting on UDP port %d. Start or load a mission; the others join with your IP%s.", PORT,
           steam::up ? " or through Steam" : "");
}

// coop2leave: el que se une se va de la partida; el host deja de crear partida (los demas vuelven al menu)
void Cmd_Leave()
{
    Packet bye(M_BYE);  // 3 veces: UDP; el otro lado atiende el primero
    if (g_role == JOINER) {
        for (int k = 0; k < 3; ++k) bye.Send(g_host);
        JoinerLost("Disconnected.");
    } else if (g_role == HOST) {
        for (int i = 0; i < g_lobby.n; ++i)  // los que esperan en el menu
            for (int k = 0; k < 3; ++k) bye.Send(g_lobby.e[i].addr);
        for (int n = 1; n < MAX_CLIENTS; ++n) {  // un M_BYE repetido al mismo no hace nada (ya no es JOINER)
            if (!g_remote[n].active) continue;
            for (int k = 0; k < 3; ++k) bye.Send(g_remote[n].addr);
            DropRemote(n, "el host dejo de crear partida");
        }
        g_lobby.Clear();
        ClearLobbyUi();
        g_role = NONE;
        Log("host: deja de crear partida");
        Status("Stopped hosting. The game goes on single player.");
    }
}

void Cmd_Join()
{
    // coop2join <IP o nombre> (cmd_argc 0x6c0280, cmd_argv 0x6bb680, como los lee writeconfig 0x42ea40); sin
    // argumento, la del campo de la ventana Co-op (dvar coop2_ip)
    char ip[64] = "";
    bool viaSteam = false;
    if (*(int*)0x6c0280 >= 2) {
        sscanf(((const char**)0x6bb680)[1], "%63s", ip);
        viaSteam = !_strnicmp(ip, "steam:", 6);
        char cmd[96];  // el campo de la ventana Co-op la recuerda (las IP; un amigo de Steam no)
        snprintf(cmd, sizeof cmd, "seta coop2_ip \"%s\"\n", ip);
        if (!viaSteam && !strpbrk(ip, "\";")) Cbuf_AddText(cmd);
    } else if (uint8_t* d = Dvar_FindVar("coop2_ip")) {
        const char* v = *(const char**)(d + 8);
        if (v) sscanf(v, "%63s", ip);
    }
    if (!ip[0]) {
        Status("Type the host's IP first.");
        return;
    }
    if (viaSteam) {  // coop2join steam:<SteamID64>: los paquetes van por Steam (Packet::Send / Poll)
        uint64_t id = _strtoui64(ip + 6, nullptr, 10);
        if (!steam::Start() || !id) {
            Status(steam::up ? "That Steam friend is not valid." : "Steam is not running.");
            return;
        }
        OpenSocket(0);
        g_host = steam::Addr(g_steamPeer, id);
        char name[64];
        steam::Latin1(steam::Name(id), name, sizeof name);
        g_role = JOINER;
        g_joined = false;
        g_hostHeard = GetTickCount();
        Log("joiner: uniendome por Steam a %s (%I64u)", name, id);
        Status("Joining %s through Steam...", name);
        JoinerSendJoin();
        return;
    }
    if (!OpenSocket(0)) return;
    g_host = {};
    g_host.sin_family = AF_INET;
    g_host.sin_port = htons(PORT);
    g_host.sin_addr.s_addr = inet_addr(ip);
    if (g_host.sin_addr.s_addr == INADDR_NONE) {
        hostent* h = gethostbyname(ip);
        if (!h) {
            Status("Could not find %s.", ip);
            return;
        }
        memcpy(&g_host.sin_addr, h->h_addr_list[0], 4);
    }
    g_role = JOINER;
    g_joined = false;
    g_hostHeard = GetTickCount();
    Log("joiner: uniendome a %s:%d", ip, PORT);
    Status("Joining %s...", ip);
    JoinerSendJoin();
}

// Steam en cada frame: arranca (reintenta cada 10 s, Steam se puede abrir despues), atiende sus avisos ("Unirse a la
// partida" desde la lista de amigos), anuncia al host (rich presence codcoop2=host; CoD1 usa codcoop) y arma la lista
// de amigos que hostean para los botones "Join <nombre>" de la ventana Co-op (ui_coop2_steam1..3).
constexpr int STEAM_BUTTONS = 3;
uint64_t g_steamHosts[STEAM_BUTTONS];
void OnSteamJoin(const char* connect)
{
    Log("steam: unirse desde la lista de amigos (%s)", connect);
    if (!strncmp(connect, "+coop2join steam:", 17) && !strpbrk(connect, ";\"\n")) {
        char cmd[96];
        snprintf(cmd, sizeof cmd, "%s\n", connect + 1);
        Cbuf_AddText(cmd);
    }
}
void SteamFrame()
{
    static int said;  // 1 avisado que no hay Steam, 2 que esta listo
    if (!steam::Start()) {
        if (!said) {
            Log("steam: no disponible (%s), solo por IP", steam::error);
            Cbuf_AddText("set ui_coop2_steam \"Steam is closed: you can only join by IP.\"\n");
            said = 1;
        }
        return;
    }
    if (said != 2) Log("steam: listo (%I64u)", steam::MyId()), said = 2;
    steam::Poll(OnSteamJoin);
    static DWORD last;
    if (GetTickCount() - last < 2000) return;
    last = GetTickCount();
    static int presence = -1;
    int hosting = g_role == HOST;
    if (hosting != presence) {
        char connect[64];
        snprintf(connect, sizeof connect, "+coop2join steam:%I64u", steam::MyId());
        steam::SetPresence("codcoop2", hosting ? "host" : "");
        steam::SetPresence("connect", hosting ? connect : "");
        steam::SetPresence("status", hosting ? "Hosting CoD2 Coop" : "");
        presence = hosting;
    }
    uint64_t hosts[STEAM_BUTTONS] = {};
    int count = 0;
    if (!g_lobbyUi)  // en un lobby la ventana muestra los jugadores en ese lugar
        steam::ForEachHost([&](uint64_t id) { if (count < STEAM_BUTTONS) hosts[count++] = id; }, "codcoop2");
    static int shown = -1;
    if (count != shown) {
        Cbuf_AddText(count ? "set ui_coop2_steam \"Steam friends hosting a game:\"\n"
                           : "set ui_coop2_steam \"Steam: none of your friends is hosting yet.\"\n");
        shown = count;
    }
    for (int i = 0; i < STEAM_BUTTONS; ++i) {
        if (hosts[i] == g_steamHosts[i]) continue;
        g_steamHosts[i] = hosts[i];
        char name[48] = "", cmd[128];
        if (hosts[i]) steam::Latin1(steam::Name(hosts[i]), name, sizeof name);
        for (char* c = name; *c; ++c)
            if (*c == '"' || *c == ';') *c = '\'';
        snprintf(cmd, sizeof cmd, "set ui_coop2_steam%d \"Join %s\"\nset ui_coop2_steamon%d %d\n", i + 1, name, i + 1,
                 hosts[i] ? 1 : 0);
        Cbuf_AddText(cmd);
    }
}
// coop2joinsteam <1-3>: el boton "Join <nombre>" de la ventana Co-op
void Cmd_JoinSteam()
{
    int i = *(int*)0x6c0280 >= 2 ? atoi(((const char**)0x6bb680)[1]) - 1 : -1;
    if (i < 0 || i >= STEAM_BUTTONS || !g_steamHosts[i]) return;
    char cmd[64];
    snprintf(cmd, sizeof cmd, "coop2join steam:%I64u\n", g_steamHosts[i]);
    Cbuf_AddText(cmd);
}
}  // namespace

// ---------- ganchos ----------
DWORD g_joinerSent;  // joiner: ultimo paquete al host (usercmd o M_PING)
// El cliente local llama a ClientThink(0) directo (0x409f76) con el usercmd ya copiado en svs.clients[0]: el que se
// une no lo aplica en su juego (congelado), se lo manda al host.
extern "C" void __cdecl Cod2_LocalThink()
{
    if (g_role == JOINER && g_joined) {
        // A cientos de FPS cada usercmd mueve ~1 ms y el Pmove redondea la posicion en cada paso: el jugador casi no
        // avanza en el host. Se manda el ultimo cada 15 ms (o antes si cambian los botones).
        const uint8_t* cmd = Client(0) + CL_LASTUSERCMD;
        static int lastTime, lastButtons;
        int time = *(const int*)cmd, buttons = *(const int*)(cmd + 4);
        if (time - lastTime < 15 && time >= lastTime && buttons == lastButtons) return;
        lastTime = time, lastButtons = buttons;
        Packet p(M_CMD);
        p.Put(cmd, USERCMD_SIZE);
        p.Send(g_host);
        g_joinerSent = GetTickCount();
        static DWORD lastLog;
        static int count;
        ++count;
        if (GetTickCount() - lastLog > 2000) {
            lastLog = GetTickCount();
            Log("joiner: %d usercmds mandados (hora %d)", count, *(int*)(Client(0) + CL_LASTUSERCMD));
            count = 0;
        }
        return;
    }
    if (g_role == HOST && g_downed[0]) DownedCmd(Client(0) + CL_LASTUSERCMD);
    ClientThink(0);
}

// Bloque: +0 largo del texto, +4 ultimo comando, +8 el anterior al bloque, +0xc texto, +0x200c posicion de cada
// comando en el texto (anillo de 256). Si el bloque anterior todavia se esta mandando, los comandos nuevos se le
// agregan: si no, el que se une se perdia los de ese frame.
bool AppendCommands(const uint8_t* block)
{
    int prev = *(const int*)(block + 8), seq = *(const int*)(block + 4);
    if (prev != *(int*)(g_block + 4)) return false;
    int& len = *(int*)g_block;
    const int* from = (const int*)(block + BLOCK_OFFSETS);
    int* to = (int*)(g_block + BLOCK_OFFSETS);
    for (int i = prev + 1; i <= seq; ++i) {
        int at = from[i & 0xff], room = BLOCK_OFFSETS - BLOCK_TEXT;
        if (at < 0 || at >= room) return false;
        const char* text = (const char*)block + BLOCK_TEXT + at;
        int n = (int)strnlen(text, room - at) + 1;
        if (len + n > room) return false;
        memcpy(g_block + BLOCK_TEXT + len, text, n);
        to[i & 0xff] = len;
        len += n;
    }
    *(int*)(g_block + 4) = seq;
    return true;
}

// Avisos del juego a un jugador (SV_GameSendServerCommand 0x447740, reemplazada: ECX = cliente, EAX = texto): recoger
// armas o municion, pistas de Usar, cambiar de arma ("sw"). El SP solo manda al cliente 0 o a todos (-1); los de 1..3
// se tiraban. Los del cliente 0 son del host, pero su bloque de comandos les llega a los remotos y veian los avisos del
// host (issue #13). Con remotos van marcados con HOST_ONLY: Cod2_Reliable le saca la marca al bloque del host y en la
// copia para los remotos los cambia por un "print" vacio.
constexpr char HOST_ONLY = '\x01';
extern "C" void __cdecl Cod2_GameCommand(int client, const char* text)
{
    if (client < -1 || client > 0 || !text) return;
    char marked[1024];
    if (client == 0 && g_role == HOST && AnyRemote()) {
        marked[0] = HOST_ONLY;
        snprintf(marked + 1, sizeof marked - 1, "%s", text);
        text = marked;
    }
    uint8_t* cl = client < 0 ? nullptr : Client(client);
    const char* fmt = "%s";
    asm volatile("push %1\n\tpush %2\n\tcall *%3\n\tadd $8, %%esp" : "+c"(cl) : "r"(text), "r"(fmt), "r"((uintptr_t)0x44a3b0)
                 : "eax", "edx", "memory");
}

// El cambio de arma del host ("sw %i" y "offhand %i"; 0x532060 y 0x5320b0 al levantar un arma y switchToWeapon, 0x4e5d80
// al cargar una partida) va directo a
// SV_SendServerCommand (0x44a3b0, ECX = cliente) sin pasar por Cod2_GameCommand: les llegaba a los remotos con el bloque
// del host y el que tenia esa arma cambiaba a ella (issue #29). Con la misma marca que los avisos.
extern "C" void __cdecl Cod2_SwitchCommand(uint8_t* cl, const char* text)
{
    Cod2_GameCommand(cl ? (cl == Client(0) ? 0 : 1) : -1, text);
}

// comandos prev+1..seq de un bloque con la marca HOST_ONLY: para los remotos quedan en "print" (o vacios si no entra),
// para el host se les saca la marca
void ScrubHostOnly(uint8_t* b, int prev, int seq, bool forRemotes)
{
    const int* at = (const int*)(b + BLOCK_OFFSETS);
    int room = BLOCK_OFFSETS - BLOCK_TEXT;
    for (int i = prev + 1; i <= seq; ++i) {
        int o = at[i & 0xff];
        if (o < 0 || o >= room) continue;
        char* t = (char*)b + BLOCK_TEXT + o;
        if (t[0] != HOST_ONLY) continue;
        size_t n = strnlen(t, room - o);
        if (!forRemotes) memmove(t, t + 1, n);  // n bytes desde t + 1: el texto y su 0
        else if (n >= 6) memcpy(t, "print", 6);
        else t[0] = 0;
    }
}

// SV_FinishFrame, antes de pasarle al cliente local los comandos del servidor (EBX = bloque). Devuelve el bloque a
// pasar o 0 para no pasar nada.
extern "C" uint8_t* __cdecl Cod2_Reliable(uint8_t* block)
{
    int prev = *(int*)(block + 8), seq = *(int*)(block + 4);
    if (g_role == HOST && seq != prev) {  // comandos nuevos este frame
        if (g_blockSends <= 0 || !AppendCommands(block)) memcpy(g_block, block, BLOCK_SIZE);
        g_blockSends = 3;
        ScrubHostOnly(g_block, prev, seq, true);
        ScrubHostOnly(block, prev, seq, false);
    }
    if (g_role == JOINER && g_joined) return nullptr;  // los del juego local no; los del host en Cod2_Snapshot
    return block;
}

// pruebas: un comando de consola escrito en cod2coop.cmd (cod2coop_join.cmd en el que se une) se ejecuta y el
// archivo se borra (tools/run2.ps1 cmd host|join "<comando>")
char g_cmdFile[MAX_PATH];
void PollCommandFile()
{
    FILE* f = g_cmdFile[0] ? fopen(g_cmdFile, "rb") : nullptr;
    if (!f) return;
    char text[1024];
    size_t n = fread(text, 1, sizeof text - 2, f);
    fclose(f);
    DeleteFileA(g_cmdFile);
    text[n] = '\n';
    text[n + 1] = 0;
    Log("cmd: %s", text);
    Cbuf_AddText(text);
}

// SV_FinishFrame, en lugar del snapshot del cliente local. Devuelve 1 para mandar el snapshot local.
extern "C" int __cdecl Cod2_Snapshot()
{
    PollCommandFile();
    g_lastLevelFrame = GetTickCount();
    Poll();
    if (g_role == HOST) {
        static DWORD last;
        DWORD now = GetTickCount();
        float dt = last ? (now - last) / 1000.0f : 0.05f;
        last = now;
        HostDowned(dt > 0.2f ? 0.2f : dt);
        HostFallen();
        HostRemoteHealth();
        HostBodies();
        HostMirrorSentients();
        HostWaitingJoin();
        ShowTurrets(g_hostHiddenTurrets, g_hostHiddenCount);  // por si Cod2_AfterSnapshot no corrio
        PlayersAsBodies(true);  // Cod2_AfterSnapshot lo deshace despues del snapshot local
        HostSendSnapshots();
        g_hostHiddenCount = HideOthersTurrets(0, g_hostHiddenTurrets, 16);  // para el cliente del host (0x4a4330)
        if (g_hostHiddenCount) {
            static uint8_t* logged;
            if (logged != g_hostHiddenTurrets[0]) {
                logged = g_hostHiddenTurrets[0];
                Log("host: torreta %d en uso por el jugador %d, se dibuja normal", (int)(logged - Entity(0)) / GENTITY_SIZE,
                    *(int*)(logged + ENT_TURRET_USER) + 1);
            }
        }
        return 1;
    }
    if (g_role == JOINER) {
        if (!g_joined) {
            if (g_mapLoadSince && GetTickCount() - g_mapLoadSince > 120000) g_mapLoadSince = 0;  // el mapa no cargo
            if (!g_mapLoadSince && GetTickCount() - g_lastJoinTry > 1000) JoinerSendJoin();
            return 1;
        }
        if (GetTickCount() - g_hostHeard > HOST_TIMEOUT) {
            JoinerLost("Lost the connection to the host.");
            return 1;
        }
        JoinerSendModels();
        if (GetTickCount() - g_joinerSent > 1000) {  // con un menu abierto el cliente no genera usercmds
            Packet(M_PING).Send(g_host);
            g_joinerSent = GetTickCount();
        }
        if (g_rxBlockNew) {
            g_rxBlockNew = false;
            DeliverCommands(g_rxBlock);
        }
        if (g_rxSnapNew) {
            g_rxSnapNew = false;
            ParseSnapshot();
        }
        return 0;
    }
    return 1;
}

// DObj_Free (0x42f760, ECX = entidad): el juego borra el DObj de los jugadores (no tienen modelo) en cada frame y el
// cliente nunca llega a copiar el cuerpo. Devuelve 1 para no borrarlo. G_FreeEntity (fin del nivel, cargar partida)
// si lo borra.
constexpr uintptr_t G_FREE_ENTITY_FREE = 0x4d7d41;
extern "C" int __cdecl Cod2_KeepDObj(int e, uintptr_t caller)
{
    if (g_ourFree || e < 0 || e >= MAX_CLIENTS || !g_bodyTree[e] || caller == G_FREE_ENTITY_FREE) return 0;
    uint8_t* d = ClientDObj(e);
    if (!d || *(uint8_t**)d != g_bodyTree[e]) return 0;
    static uintptr_t seen[8];
    for (auto& s : seen) {
        if (s == caller) break;
        if (!s) {
            s = caller;
            Log("cuerpo %d: el juego lo quiere borrar desde %08x", e + 1, (unsigned)caller);
            break;
        }
    }
    return 1;
}

// coop2where -> lugar, piso, enganche y vida de cada jugador, y cuantos objetivos de la IA quedan libres
void Cmd_Where()
{
    const uint8_t* sent = *(const uint8_t**)0x1c60518;
    int free = 0;
    for (int i = 0; sent && i < 33; ++i) free += !sent[i * 0x44 + 0x3e];
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        if (*(int*)(GClient(n) + GC_CONNECTED) != 2) continue;
        const float* o = (const float*)(GClient(n) + PS_ORIGIN);
        uint8_t* l = LinkParent(n);
        Log("coop2where %d: %.0f %.0f %.0f, piso %x, enganche %d, vida %d de %d, arma %d, objetivos libres %d", n + 1, o[0], o[1],
            o[2], *(int*)(GClient(n) + 0x60), l ? (int)(l - (uint8_t*)G_ENTITIES) / GENTITY_SIZE : -1,
            *(int*)(Entity(n) + GE_HEALTH), *(int*)(Entity(n) + GE_MAXHEALTH), *(int*)(GClient(n) + 0xb0), free);
    }
}
#ifdef COOP_PRUEBAS
// Comandos de los builds de prueba (-DCOOP_PRUEBAS):
// coop2endmission -> fin de mision como en el juego (maps/_endmission::nextmission: armas que se conservan, mapa que
//   sigue y missionsuccess)
// coop2kill <jugador 1-4> -> ese jugador mata al soldado enemigo mas cercano (G_Damage con el de atacante)
// coop2select <arma> -> al host se le elige esa arma como al levantarla (0x532060: ESI = cliente, EAX = arma)
// coop2goto <targetname> -> lleva al host al medio de esa entidad (absmin/absmax en ent+0xc4/+0xd0)
// coop2melee -> el jugador 2 cara a cara con el soldado enemigo mas cercano, los dos con vida de sobra
// coop2guns -> armas fijas con usuario o cerca del jugador 2 (quien las usa, marcas y sonido en bucle)
// coop2mount <jugador> -> sube a ese jugador a la MG42 mas cercana con la funcion del juego (0x51db50)
// coop2crush <targetname> -> ese vehiculo, como si fuera andando, empuja al jugador 2 (0x50fe40)
// coop2ride <targetname> <0|1> -> engancha al host a ese vehiculo, o lo suelta y lo deja al lado como los scripts
// coop2fillsent <0|1> -> ocupa (o suelta) todos los objetivos libres de la IA, como con 32 soldados vivos
int g_endMission;
void RunEntThread(int ent, int handle);
void TestHandles()
{
    static const char file[] = "maps/_endmission", label[] = "nextmission";
    g_endMission = 0;
    if (!((int(__cdecl*)(const char*))0x45e060)(file)) return;
    uintptr_t h = (uintptr_t)file;
    asm volatile("push %1\n\tcall *%2\n\tadd $4, %%esp" : "+a"(h) : "r"(label), "r"((uintptr_t)0x45dc30)
                 : "ecx", "edx", "memory");
    g_endMission = (int)h;
}
void Cmd_EndMission()
{
    Log("coop2endmission: %d", g_endMission);
    RunEntThread(0, g_endMission);
}
void Cmd_Kill()
{
    const char** argv = (const char**)0x6bb680;
    int n = *(int*)0x6c0280 < 2 ? -1 : atoi(argv[1]) - 1, best = -1;
    if (n < 0 || n >= MAX_CLIENTS || !PlayerIn(n)) return;
    float bestD = 1e30f;
    const float* o = (const float*)(GClient(n) + PS_ORIGIN);
    for (int e = MAX_CLIENTS; e < MAX_ENTS; ++e) {
        uint8_t* a = Entity(e);
        uint8_t* s = a[0xa4] && a[0] == 9 ? *(uint8_t**)(a + 0x104) : nullptr;  // en uso, soldado, su sentient (+4 equipo)
        if (!s || *(int*)(a + GE_HEALTH) <= 0 || *(int*)(s + 4) != 1) continue;
        const float* q = (const float*)(a + 0xdc);
        float d = (q[0] - o[0]) * (q[0] - o[0]) + (q[1] - o[1]) * (q[1] - o[1]) + (q[2] - o[2]) * (q[2] - o[2]);
        if (d < bestD) bestD = d, best = e;
    }
    if (best < 0) { Log("coop2kill: no hay enemigos vivos"); return; }
    uint8_t* a = Entity(best);
    float dir[3] = {1, 0, 0}, point[3];
    memcpy(point, a + 0xdc, 12);
    point[2] += 40;
    Log("coop2kill %d: soldado %d a %.0f, vida %d", n + 1, best, sqrtf(bestD), *(int*)(a + GE_HEALTH));
    Cod2_GDamage(a, Entity(n), Entity(n), dir, point, 5000, 0, 2, 0);
    Log("coop2kill: queda con vida %d", *(int*)(a + GE_HEALTH));
}
void Cmd_Melee()
{
    if (!PlayerIn(1)) return;
    float *o = (float*)(GClient(1) + PS_ORIGIN), bestD = 1e30f;
    int best = -1;
    for (int e = MAX_CLIENTS; e < MAX_ENTS; ++e) {
        uint8_t* a = Entity(e);
        uint8_t* s = a[0xa4] && a[0] == 9 ? *(uint8_t**)(a + 0x104) : nullptr;
        if (!s || *(int*)(a + GE_HEALTH) <= 0 || *(int*)(s + 4) != 1) continue;
        const float* q = (const float*)(a + 0xdc);
        float d = (q[0] - o[0]) * (q[0] - o[0]) + (q[1] - o[1]) * (q[1] - o[1]) + (q[2] - o[2]) * (q[2] - o[2]);
        if (d < bestD) bestD = d, best = e;
    }
    if (best < 0) { Log("coop2melee: no hay enemigos vivos"); return; }
    if (bestD > 60 * 60) {
        const float *q = (const float*)(Entity(best) + 0xdc), yaw = *(const float*)(Entity(best) + 0xec) * 0.0174533f;
        float to[3] = {q[0] + 45 * cosf(yaw), q[1] + 45 * sinf(yaw), q[2] + 8};
        memcpy(o, to, 12), memcpy(Entity(1) + 0xdc, to, 12), memcpy(Entity(1) + 0x20, to, 12);
    }
    SetHealth(1, 5000), g_downed[1] = false;
    *(int*)(Entity(best) + GE_HEALTH) = 5000;
    Log("coop2melee: el jugador 2 frente al soldado %d (estaba a %.0f)", best, sqrtf(bestD));
}
void Cmd_Guns()
{
    const float* o = (const float*)(GClient(1) + PS_ORIGIN);
    for (int e = MAX_CLIENTS, num = *(int*)LEVEL_NUM_ENTITIES; e < num; ++e) {
        uint8_t* g = Entity(e);
        const char* c = ClassName(g);
        if (!g[0xa4] || (strncmp(c, "misc_", 5) && strcmp(c, "script_vehicle"))) continue;
        const float* q = (const float*)(g + 0xdc);
        float d = sqrtf((q[0] - o[0]) * (q[0] - o[0]) + (q[1] - o[1]) * (q[1] - o[1]) + (q[2] - o[2]) * (q[2] - o[2]));
        if (*(int*)(g + 0xf4) == 0x7ff && (d > 150 || c[0] == 's')) continue;
        Log("coop2guns: %s %d a %.0f, usuario %d, activa %d, sonido %d, marcas %x, libre %s", c, e, d, *(int*)(g + 0xf4), g[0x112],
            *(uint16_t*)(g + 6), *(uint32_t*)(g + 0x10), *(int*)(g + 0xf4) == 0x7ff ? "si" : "NO");
    }
    for (int n = 0; n < 2; ++n)
        Log("coop2guns: jugador %d marcas %x, mira fija %d en %d", n + 1, *(uint32_t*)(GClient(n) + 0x7c), *(int*)(GClient(n) + 0x564),
            *(int*)(GClient(n) + 0x568));
}
void Cmd_Mount()
{
    int n = *(int*)0x6c0280 > 1 ? atoi(((const char**)0x6bb680)[1]) - 1 : 1;
    if (n < 0 || n >= MAX_CLIENTS || !PlayerIn(n)) return;
    const float* o = (const float*)(GClient(n) + PS_ORIGIN);
    uint8_t* best = nullptr;
    float bd = 0;
    for (int e = MAX_CLIENTS, num = *(int*)LEVEL_NUM_ENTITIES; e < num; ++e) {
        uint8_t* g = Entity(e);
        if (!g[0xa4] || strcmp(ClassName(g), "misc_turret") || *(int*)(g + 0xf4) != 0x7ff) continue;
        const float* q = (const float*)(g + 0xdc);
        float d = (q[0] - o[0]) * (q[0] - o[0]) + (q[1] - o[1]) * (q[1] - o[1]) + (q[2] - o[2]) * (q[2] - o[2]);
        if (!best || d < bd) best = g, bd = d;
    }
    if (!best) { Log("coop2mount: no hay MG42 libre"); return; }
    ((void(__cdecl*)(uint8_t*, uint8_t*))0x51db50)(best, Entity(n));
    Log("coop2mount: jugador %d en la MG42 a %.0f", n + 1, sqrtf(bd));
}
void Cmd_Crush()
{
    for (int e = MAX_CLIENTS, num = *(int*)LEVEL_NUM_ENTITIES; e < num && *(int*)0x6c0280 > 1; ++e) {
        uint8_t* v = Entity(e);
        uint16_t t = *(uint16_t*)(v + 0x120);
        if (!v[0xa4] || !t || strcmp((const char*)(*(uintptr_t*)SL_STRINGS + 4 + t * 8), ((const char**)0x6bb680)[1])) continue;
        static float move[3] = {8, 0, 0}, turn[3];
        uint8_t* ent = Entity(1);
        float *m = move, *r = turn;
        asm volatile("push %4\n\tcall *%5\n\tadd $4, %%esp" : "+S"(ent), "+D"(v), "+d"(m), "+c"(r)
                     : "r"(move), "r"((uintptr_t)0x50fe40) : "eax", "memory", "cc");
        Log("coop2crush: jugador 2 %s, enganche %d -> vida %d", *(uint32_t*)(GClient(1) + 0xc) & 1 ? "cuerpo a tierra" : "de pie",
            *(void**)(Entity(1) + 0x1c8) ? 1 : 0, *(int*)(Entity(1) + GE_HEALTH));
        return;
    }
}
void Cmd_Ride()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 3) return;
    if (!atoi(argv[2])) {
        Unlink(0);
        float* o = (float*)(GClient(0) + PS_ORIGIN);
        o[1] += 16, o[2] += 8;
        memcpy(Entity(0) + 0xdc, o, 12), memcpy(Entity(0) + 0x20, o, 12);
        Log("coop2ride: el host se suelta en %.0f %.0f %.0f", o[0], o[1], o[2]);
        return;
    }
    for (int e = MAX_CLIENTS, num = *(int*)LEVEL_NUM_ENTITIES; e < num; ++e) {
        uint16_t t = *(uint16_t*)(Entity(e) + 0x120);
        if (!Entity(e)[0xa4] || !t || strcmp((const char*)(*(uintptr_t*)SL_STRINGS + 4 + t * 8), argv[1])) continue;
        float* o = (float*)(GClient(0) + PS_ORIGIN);
        memcpy(o, Entity(e) + 0xdc, 12), o[2] += 60;
        memcpy(Entity(0) + 0xdc, o, 12);
        Log("coop2ride: host a %s %d (%s): %d", argv[1], e, ClassName(Entity(e)), LinkTo(0, Entity(e)));
        return;
    }
    Log("coop2ride: no hay '%s'", argv[1]);
}
void Cmd_Select()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 2) return;
    int w = atoi(argv[1]), who = 0;
    Log("coop2select %d", w);
    asm volatile("call *%2" : "+a"(w), "+S"(who) : "r"((uintptr_t)0x532060) : "ecx", "edx", "memory");
}
void Cmd_Goto()
{
    const char** argv = (const char**)0x6bb680;
    if (*(int*)0x6c0280 < 2) return;
    for (int e = MAX_CLIENTS; e < MAX_ENTS; ++e) {
        uint8_t* a = Entity(e);
        if (!a[0xa4]) continue;
        for (int o = 0x118; o < 0x124; o += 2) {
            uint16_t h = *(uint16_t*)(a + o);
            if (!h || strcmp((const char*)(*(uintptr_t*)SL_STRINGS + 4 + h * 8), argv[1])) continue;
            const float *lo = (const float*)(a + 0xc4), *hi = (const float*)(a + 0xd0);
            if (hi[2] < -5000) { Log("coop2goto %s: apagado", argv[1]); return; }  // triggerOff lo baja 10000
            // al medio (abajo puede ser bajo el terreno), mirando a yaw 90: G_SetOrigin 0x4e8890 (EAX, EDX), SetClientViewAngle 0x4e8940 (ESI, EAX)
            float to[3] = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2}, ang[3] = {0, 90, 0};
            uint8_t* h0 = Entity(0);
            float *pt = to, *pa = ang;
            asm volatile("call *%3" : "+a"(h0), "+d"(pt) : "m"(to), "r"((uintptr_t)0x4e8890) : "ecx", "memory", "cc", "st");
            uint8_t* h1 = Entity(0);
            asm volatile("call *%3" : "+a"(pa), "+S"(h1) : "m"(ang), "r"((uintptr_t)0x4e8940) : "ecx", "edx", "memory", "cc", "st");
            memset(GClient(0) + PS_VELOCITY, 0, 12);
            *(int*)(Entity(0) + GE_HEALTH) = 5000;  // que no lo maten mientras se prueba
            Log("coop2goto %s: entidad %d (+%x), %.0f %.0f %.0f a %.0f %.0f %.0f", argv[1], e, o, lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
            return;
        }
    }
    Log("coop2goto %s: no esta", argv[1]);
}
void Cmd_FillSent()
{
    const char** argv = (const char**)0x6bb680;
    static bool mine[33];
    uint8_t* sent = *(uint8_t**)0x1c60518;
    if (*(int*)0x6c0280 < 2 || !sent) return;
    bool fill = atoi(argv[1]);
    int count = 0;
    for (int i = 0; i < 33; ++i) {
        uint8_t* s = sent + i * 0x44;
        if (fill && !s[0x3e]) memset(s, 0, 0x44), *(uint8_t**)s = Entity(0), s[0x3e] = 1, mine[i] = true, ++count;
        else if (!fill && mine[i]) s[0x3e] = 0, mine[i] = false, ++count;
    }
    Log("coop2fillsent %d: %d lugares", fill, count);
}
#endif

void RegisterCommands()
{
    static bool done;
    if (done) return;
    done = true;
    Cmd_AddCommand("coop2host", Cmd_Host);
    Cmd_AddCommand("coop2join", Cmd_Join);
    Cmd_AddCommand("coop2leave", Cmd_Leave);
    Cmd_AddCommand("coop2hurt", Cmd_Hurt);
    Cmd_AddCommand("coop2bring", Cmd_Bring);
    Cmd_AddCommand("coop2ammo", Cmd_Ammo);
    Cmd_AddCommand("coop2touch", Cmd_Touch);
    Cmd_AddCommand("coop2msg", Cmd_Msg);
    Cmd_AddCommand("coop2save", Cmd_Save);
    Cmd_AddCommand("coop2where", Cmd_Where);
#ifdef COOP_PRUEBAS
    Cmd_AddCommand("coop2endmission", Cmd_EndMission);
    Cmd_AddCommand("coop2kill", Cmd_Kill);
    Cmd_AddCommand("coop2select", Cmd_Select);
    Cmd_AddCommand("coop2melee", Cmd_Melee);
    Cmd_AddCommand("coop2guns", Cmd_Guns);
    Cmd_AddCommand("coop2ride", Cmd_Ride);
    Cmd_AddCommand("coop2crush", Cmd_Crush);
    Cmd_AddCommand("coop2mount", Cmd_Mount);
    Cmd_AddCommand("coop2fillsent", Cmd_FillSent);
    Cmd_AddCommand("coop2goto", Cmd_Goto);
#endif
    Cmd_AddCommand("coop2clientcs", Cmd_ClientCs);
    Cmd_AddCommand("coop2weapons", Cmd_Weapons);
    Cmd_AddCommand("coop2joinsteam", Cmd_JoinSteam);
    if (!Dvar_FindVar("coop2_ip")) Cbuf_AddText("seta coop2_ip \"\"\n");
    if (!Dvar_FindVar("coop2_friendlyfire")) Cbuf_AddText("seta coop2_friendlyfire 0\n");
}

// El menu de pausa (ESC: UI_SetActiveMenu pone cl_paused 1 en 0x4c669b y abre "main") congela el servidor local
// (SV_Frame 0x44a9d0 no corre con cl_paused): en el host eso paraba a todos, y en el que se une dejaba de procesar
// los snapshots del host. Ademas cada frame (0x44ab70) pone cl_paused 1 si hay un menu en pantalla completa (0x4cf6a0,
// salto en 0x44ab93). En coop el menu no pausa, como en multijugador; la pantalla de inicio ("pregame", 0x4c66ef) pone
// cl_paused 1 por su cuenta y sigue pausando. main.menu elige los botones de partida en curso con cl_paused: el de
// zz_coop2.iwd mira ui_coop2_paused (cl_paused, o en coop "hay un nivel corriendo").
constexpr uintptr_t MENU_PAUSE_PUSH = 0x4c669b, UI_PAUSE_CHECK = 0x44ab93;  // push 1 (cl_paused) / jne 0x44aba3
constexpr uintptr_t CL_PAUSED = 0x747ef4;
void MenuPause()
{
    static bool ok = !memcmp((void*)MENU_PAUSE_PUSH, "\x6a\x01\x68\x2c\x12\x57\x00", 7) &&
                     !memcmp((void*)UI_PAUSE_CHECK, "\x75\x0e", 2);
    bool coop = (g_role == HOST && AnyRemote()) || (g_role == JOINER && g_joined);
    const uint8_t push[2] = {0x6a, uint8_t(coop ? 0 : 1)};
    if (ok && memcmp((void*)MENU_PAUSE_PUSH, push, 2)) {
        hook::Write(MENU_PAUSE_PUSH, push, 2);
        hook::Write(UI_PAUSE_CHECK, coop ? "\x90\x90" : "\x75\x0e", 2);
        Log("menu de pausa: %s", coop ? "no pausa (coop)" : "pausa como en el SP");
    }
    // El SP va paso a paso: SV_Frame corre un frame y espera ([0x81500c]) a que el cgame lo tome (0x44a900, desde
    // CG_DrawActiveFrame 0x4b0040 al dibujar la escena). Con un menu en pantalla completa no se dibuja la escena y
    // el nivel quedaba quieto aunque cl_paused fuera 0: en coop se lo avanza como 0x4a4c70 (0x44a900 y, si hubo
    // snapshot, el cgame lo procesa), sin dibujar.
    if (coop && *(int*)0x81500c) {
        int full;
        uintptr_t ui = 0x10fec30;  // UI_IsFullscreen (0x4cf6a0, ECX = contexto de la UI)
        asm volatile("call *%2" : "=a"(full), "+c"(ui) : "r"((uintptr_t)0x4cf6a0) : "edx", "memory");
        if (full) asm volatile("call *%0" : : "r"((uintptr_t)0x4a4c70) : "eax", "ecx", "edx", "memory");
    }
    uint8_t* clPaused = *(uint8_t**)CL_PAUSED;
    // El que se une saltea solo "Haz clic para empezar" (pregame, UI_SetActiveMenu 6, ultimo menu en 0x1cbad74):
    // hace lo mismo que el clic (uiScript playerstart -> UI_PlayerStart 0x4c54c0)
    if (g_role == JOINER && g_joined && *(int*)0x1cbad74 == 6 && clPaused && clPaused[8]) {
        ((void(__cdecl*)())0x4c54c0)();
        Log("joiner: pantalla de inicio salteada");
    }
    uint8_t* svRunning = Dvar_FindVar("sv_running");
    int paused = (clPaused && clPaused[8]) || (coop && svRunning && svRunning[8]);
    static int last = -1;
    if (paused != last) {
        Cbuf_AddText(paused ? "set ui_coop2_paused 1\n" : "set ui_coop2_paused 0\n");
        last = paused;
    }
}

// Brujula: el cgame dibuja como amigos a los actores marcados que vio hace menos de 800 ms (0x4c0fd4: lugar
// 0x1c630bc[entidad] de la tabla 0xf79a88, 32 lugares de 0x18 bytes: hora, x, y, yaw). Los jugadores no son actores:
// en coop cada juego anota a los demas jugadores en los lugares 31..28 con la posicion de su centity (0xf7eb80 +
// e * 0x184: valido +0x140, lerpOrigin +0x148, yaw +0x158).
// Un companero caido va con la posicion que manda el host y se dibuja como una cruz roja (Cod2_CompassIcon). La brujula
// se esconde sola a los hud_fade_compass segundos (8) de la ultima vez que hizo falta: con un companero caido se la
// vuelve a mostrar en cada frame (0x4a6130, cdecl parte del HUD: 2 = menu "Compass").
constexpr uintptr_t CG_TIME = 0xf708dc, CG_ENTITIES = 0xf7eb80, COMPASS_FRIENDS = 0xf79a88, SHOW_HUD_PART = 0x4a6130;
constexpr int CENT_SIZE = 0x184, FRIEND_SIZE = 0x18;
void CompassFrame()
{
    bool host = g_role == HOST && AnyRemote(), joiner = g_role == JOINER && g_joined;
    if (!host && !joiner) return;
    int me = joiner ? g_slot : 0, now = *(int*)CG_TIME;
    for (int n = 0; n < MAX_CLIENTS; ++n) {
        const uint8_t* cent = (const uint8_t*)CG_ENTITIES + n * CENT_SIZE;
        bool fallen = Fallen(n);
        if (n == me || (host && !g_remote[n].active) || (!fallen && !cent[0x140])) continue;
        uint8_t* slot = (uint8_t*)COMPASS_FRIENDS + (31 - n) * FRIEND_SIZE;
        *(int*)slot = now;
        if (fallen) ((void(__cdecl*)(int))SHOW_HUD_PART)(2);
        memcpy(slot + 4, fallen ? (const uint8_t*)g_fallen.pos[n] : cent + 0x148, 8);
        *(float*)(slot + 0xc) = *(const float*)(cent + 0x158);
    }
}

// Por cada aliado de la brujula, antes de dibujar la flecha (llamadas a 0x4b0310 en 0x4c13d1 y 0x4c1449; r = x, y,
// ancho, alto, angulo, color y material). Devuelve 1 si es un companero caido: va la cruz y no la flecha.
extern "C" int __cdecl Cod2_CompassIcon(const uint8_t* slot, const float* r)
{
    int n = 31 - (int)(slot - (const uint8_t*)COMPASS_FRIENDS) / FRIEND_SIZE;
    if (n < 0 || n >= MAX_CLIENTS || !Fallen(n)) return 0;
    compass::DrawFallen(r, [](float x, float y, float w, float h, const float* color) {
        ((void(__cdecl*)(float, float, float, float, float, const float*, void*))0x4b0310)(x, y, w, h, 0, color,
                                                                                            *(void**)0xf5b494);  // "white"
    });
    return 1;
}

// Com_Frame (0x42ed20), en cada frame del juego: sin nivel corriendo (menu, carga) Cod2_Snapshot no se llama; el que
// se une igual pide entrar y recibe el mapa a cargar. El host solo atiende dentro del nivel.
// Cierre sin manejar: codigo, direccion, registros y posibles direcciones de retorno (codigo del exe o de una DLL) al
// registro; despues sigue el manejador que hubiera. Se pone en el primer frame, despues de que el juego ponga el suyo.
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevCrashFilter;
static LONG WINAPI CrashLog(EXCEPTION_POINTERS* ep)
{
    crashlog::Write(ep, [](const char* fmt, auto... args) { Log(fmt, args...); });
    return g_prevCrashFilter ? g_prevCrashFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

// Error de script: el cartel solo dice archivo y linea ("see console for details"). El detalle ("undefined is not an
// entity"...) y la pila de llamadas van a la consola (0x45ff90 -> 0x42c000, cdecl canal, texto). Esas lineas tambien al
// registro, para que el jugador las mande con el log (issue #33: squadmanager.gsc 389 al caer el host, sin detalle).
using PrintMessageFn = void(__cdecl*)(int, const char*);
PrintMessageFn g_printMessage;
extern "C" void __cdecl Cod2_PrintMessage(int channel, const char* text)
{
    static int lines;  // > 0: copiando las lineas de un error de script
    if (text && strstr(text, "script runtime error")) lines = 20;
    if (text && lines > 0 && text[strspn(text, " \r\n")]) {
        --lines;
        char line[400];
        snprintf(line, sizeof line, "%s", text);
        for (char* c = line; *c; ++c)
            if (*c == '\n' || *c == '\r') *c = ' ';
        Log("consola: %s", line);
        if (!strncmp(text, "****", 4)) lines = 0;  // fin del bloque del error
    }
    g_printMessage(channel, text);
}

// El cartel "Error:" del juego (com_errorMessage) tambien al registro, para que el jugador lo pueda mandar
static void LogGameError()
{
    static DWORD last;
    static char seen[256];
    if (GetTickCount() - last < 500) return;
    last = GetTickCount();
    uint8_t* d = Dvar_FindVar("com_errorMessage");
    const char* e = d && *(const char**)(d + 8) ? *(const char**)(d + 8) : "";
    if (!*e) seen[0] = 0;
    if (!*e || !strncmp(e, seen, sizeof seen - 1)) return;
    snprintf(seen, sizeof seen, "%s", e);
    Log("error del juego: %s", e);
}

extern "C" void __cdecl Cod2_ComFrame()
{
    static bool crashLog;
    if (!crashLog) g_prevCrashFilter = SetUnhandledExceptionFilter(CrashLog), crashLog = true;
    LogGameError();
    RegisterCommands();  // coop2join tambien desde el menu principal
    MenuPause();
    CompassFrame();
    SteamFrame();
    if (g_role == HOST) HostLobbyTick();
    if (GetTickCount() - g_lastLevelFrame < 500) return;  // en un nivel atiende Cod2_Snapshot
    PollCommandFile();
    static DWORD lastPing;
    bool ping = GetTickCount() - lastPing > 1000;
    if (ping) lastPing = GetTickCount();
    if (g_role == HOST) {  // en pausa o cargando: el host no atiende, pero avisa que sigue ahi
        if (ping)
            for (int n = 1; n < MAX_CLIENTS; ++n)
                if (g_remote[n].active) Packet(M_PING).Send(g_remote[n].addr);
        if (!*LevelMap()) Poll();  // en el menu: lobby (con nivel en pausa sigue sin atender, como antes)
        return;
    }
    if (g_role != JOINER) return;
    Poll();
    if (g_role != JOINER) return;
    if (g_lobbyUi && !g_joined && !g_mapLoadSince && GetTickCount() - g_hostHeard > 10000) {
        // en el lobby y el host no manda nada (se cerro o se corto): sin la lista vieja; se sigue intentando
        ClearLobbyUi();
        Log("lobby: el host no contesta");
        Status("No answer from the host. Still trying to join...");
    }
    if (g_joined && ping) Packet(M_PING).Send(g_host);  // esperando "clic para empezar"
    if (g_joined && GetTickCount() - g_hostHeard > HOST_TIMEOUT) {
        JoinerLost("Lost the connection to the host.");
        return;
    }
    if (g_mapLoadSince && GetTickCount() - g_mapLoadSince > 120000) g_mapLoadSince = 0;
    if (!g_joined && !g_mapLoadSince && GetTickCount() - g_lastJoinTry > 1000) JoinerSendJoin();
}

// Fin de frame de cada jugador (0x4e7eb7): con pm_type >= 4 (muerto o espectador) y la hora de reaparecer (+0x866c)
// pasada, el juego recarga el ultimo punto de control (0x4e8e10). En el SP solo existe el host; un remoto en ese estado
// (en la pelicula entre misiones) hacia recargar el final de la mision anterior unos segundos despues de entrar
// (issue #32). Solo el host.
extern "C" void __cdecl Cod2_ReloadForClient(uint8_t* gclient)
{
    if (g_role != HOST || gclient == GClient(0)) {
        ((void(__cdecl*)())0x4e8e10)();
        return;
    }
    static DWORD lastLog;
    if (GetTickCount() - lastLog > 10000) {
        lastLog = GetTickCount();
        Log("jugador %d: muerto o espectador, no recarga el punto de control (pm_type %d)",
            (int)(gclient - GClient(0)) / GCLIENT_SIZE + 1, *(int*)(gclient + 4));
    }
}

extern "C" void __cdecl Cod2_AfterSnapshot()
{
    if (g_role == HOST) PlayersAsBodies(false), ShowTurrets(g_hostHiddenTurrets, g_hostHiddenCount);
}

// Scripts: los remotos no pasan por animscripts/init.gsc (anim.player thread addPlayerToSquad): sin .squad,
// battlechatter.gsc (linea 1321, enemy.squad.squadName) cortaba con "undefined is not a field object" cuando un
// soldado tenia de enemigo a un remoto. Con los scripts del nivel todavia cargados (antes de Scr_EndLoadScripts,
// llamada en 0x4eb551) se busca animscripts/squadmanager::addPlayerToSquad, y el host la corre una vez sobre cada
// remoto (HostSquads).
// battlechatter_ai::removeFromSystem: deja battleChatter en false, como tiene el script a level.player. Sin ese campo,
// al matar el remoto a un soldado, aiDeathEventThread cortaba la partida del host con "cannot cast undefined to bool"
// (battlechatter_ai.gsc 692, attacker.battleChatter; el cartel decia squadmanager.gsc 389, issue #33).
int g_noChatterHandle;
int ScriptHandle(const char* file, const char* label)
{
    if (!((int(__cdecl*)(const char*))0x45e060)(file)) return 0;  // Scr_LoadScript: ya cargado por animscripts/init
    uintptr_t h = (uintptr_t)file;  // Scr_GetFunctionHandle 0x45dc30: EAX = archivo, cdecl (etiqueta)
    asm volatile("push %1\n\tcall *%2\n\tadd $4, %%esp" : "+a"(h) : "r"(label), "r"((uintptr_t)0x45dc30)
                 : "ecx", "edx", "memory");
    Log("scripts: %s::%s = %d", file, label, (int)h);
    return (int)h;
}
extern "C" void __cdecl Cod2_BeforeEndLoadScripts()
{
#ifdef COOP_PRUEBAS
    TestHandles();
#endif
    g_squadHandle = ScriptHandle("animscripts/squadmanager", "addPlayerToSquad");
    g_noChatterHandle = ScriptHandle("animscripts/battlechatter_ai", "removeFromSystem");
}
void RunEntThread(int ent, int handle)  // como 0x4f603e: Scr_ExecEntThreadNum 0x46db10 + Scr_FreeThread 0x464ea0
{
    if (!handle) return;
    uintptr_t h = (uintptr_t)handle;
    asm volatile("push $0\n\tpush $0\n\tpush %1\n\tcall *%2\n\tadd $12, %%esp" : "+a"(h) : "r"(ent), "r"((uintptr_t)0x46db10)
                 : "ecx", "edx", "memory");
    ((void(__cdecl*)(int))0x464ea0)((uint16_t)h);
}
// anim.squads lo arma animscripts/init::main con el primer soldado (eType 9) del nivel: antes de eso
// addPlayerToSquad entraba en un bucle de errores (libya, 88ridge, duhoc_assault empiezan sin soldados). Se espera a
// ver uno vivo 1 s. No sirve un .gsc propio que espere: las partidas guardadas comparan el tamano del codigo de los
// scripts ("Save game saved with different script files", 0x4d9af3) y las del juego dejarian de cargar.
constexpr uint8_t ET_ACTOR = 9;
DWORD g_actorSince;  // host: desde cuando hay soldados en el nivel (0 = todavia ninguno; G_InitGame lo vuelve a 0)
void HostSquads()
{
    bool pending = false;
    for (int n = 1; n < MAX_CLIENTS; ++n) pending |= g_remote[n].active && !g_squadRuns[n];
    if (!pending || !g_squadHandle) return;
    DWORD now = GetTickCount();
    for (int e = MAX_CLIENTS; e < MAX_ENTS && !g_actorSince; ++e)
        if (Entity(e)[GE_INUSE] && Entity(e)[0] == ET_ACTOR) g_actorSince = now;
    if (!g_actorSince || now - g_actorSince < 1000) return;
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!g_remote[n].active || g_squadRuns[n] || !PlayerIn(n) || now - g_joinedAt[n] < 5000) continue;
        RunEntThread(n, g_squadHandle);
        RunEntThread(n, g_noChatterHandle);
        g_squadRuns[n] = 1;
        Log("host: jugador %d agregado al squad de los scripts", n + 1);
    }
}

// el que se une no corre su juego local
int(__cdecl* g_runFrame)(int, int);
extern "C" int __cdecl Cod2_RunFrame(int partial, int limit)
{
    if (g_role == JOINER && g_joined) {
        // el frame del juego es el que toma los usercmds del cliente local (0x409ed0 -> ClientThink(0), que aca
        // termina en Cod2_LocalThink): sin frame hay que pedirlos igual
        ((void(__cdecl*)())0x409ed0)();
        return 1;
    }
    // El que se une libero los DObj y arboles de su nivel al entrar: ese nivel no vuelve a correr aunque deje de estar
    // unido (aviso de cargar otro mapa, host perdido, Disconnect) hasta que cargue uno nuevo. Si corria, un actor
    // pedia el tag de su DObj inexistente (0x4d7390 -> 0x447d30) y el juego se caia.
    if (g_staleLevel) return 1;
    int r = g_runFrame(partial, limit);
    if (g_role == HOST) HostSquads(), HostRemoteTouch();
    for (int n = 1; n < MAX_CLIENTS; ++n)
        if (!Entity(n)[GE_INUSE]) FreeSentientsOf(n);  // lugar de jugador libre (tambien tras cargar una partida)
    static uint8_t* lastParent;  // para el log: a que esta enganchado el host (scripts de vehiculos y cinematicas)
    uint8_t* parent = LinkParent(0);
    if (parent != lastParent) {
        if (parent) Log("host: enganchado a la entidad %d", (int)(parent - (uint8_t*)G_ENTITIES) / GENTITY_SIZE);
        else Log("host: suelto");
        lastParent = parent;
    }
    return r;
}

asm(R"(
.intel_syntax noprefix
.globl _Cod2_LocalThinkStub
_Cod2_LocalThinkStub:
    pushad
    call _Cod2_LocalThink
    popad
    ret
.globl _Cod2_ReliableStub
_Cod2_ReliableStub:
    push ebx
    pushad
    push ebx
    call _Cod2_Reliable
    add esp, 4
    mov dword ptr [esp+28], eax
    popad
    test eax, eax
    jz 1f
    mov ebx, eax
    mov eax, 0x40f580
    call eax
1:  pop ebx
    ret
.globl _Cod2_ReloadStub
_Cod2_ReloadStub:
    pushad
    push ebp
    call _Cod2_ReloadForClient
    add esp, 4
    popad
    ret
.globl _Cod2_SnapshotStub
_Cod2_SnapshotStub:
    pushad
    call _Cod2_Snapshot
    test eax, eax
    popad
    jz 2f
    mov eax, 0x44b180
    call eax
2:  ret
.globl _Cod2_GetEntMatch
_Cod2_GetEntMatch:
    movzx edx, ax
    cmp edx, ebp
    jne 4f
    cmp edi, 1
    jb 5f
    cmp edi, 4
    jb 4f
5:  push 0x4fa0fd
    ret
4:  push 0x4fa11b
    ret
.globl _Cod2_ActorAllocStub
_Cod2_ActorAllocStub:
    call _Cod2_NoActorRoom
    test eax, eax
    jnz 1f
    push 0x4fc8d0
    ret
1:  xor eax, eax
    ret
.globl _Cod2_ActorFieldStub
_Cod2_ActorFieldStub:
    mov edx, ecx
    mov ecx, dword ptr [ecx+0x100]
    test ecx, ecx
    jz 1f
    push 0x4f9d27
    ret
1:  cmp ax, 0x8026
    jne 2f
    mov eax, dword ptr [edx+0xfc]
    test eax, eax
    jz 2f
    mov edx, 0x4ee37c
    call edx
2:  push 0x4f9d9b
    ret
.globl _Cod2_CompassIconStub
_Cod2_CompassIconStub:
    lea eax, [esp+4]
    mov ecx, dword ptr [esp+0x54]
    push eax
    push ecx
    call _Cod2_CompassIcon
    add esp, 8
    test eax, eax
    jnz 1f
    push 0x4b0310
1:  ret
.globl _Cod2_NoDObjBounds
_Cod2_NoDObjBounds:
    xor eax, eax
    mov dword ptr [edx], eax
    mov dword ptr [edx+4], eax
    mov dword ptr [edx+8], eax
    mov dword ptr [ecx], eax
    mov dword ptr [ecx+4], eax
    mov dword ptr [ecx+8], eax
    ret
.globl _Cod2_PrecacheEndStub
_Cod2_PrecacheEndStub:
    pushad
    call _Cod2_PrecacheEnd
    popad
    mov dword ptr [0x9ff014], esi
    mov dword ptr [0x1c60528], esi
    ret
.data
_g_shotRet: .long 0
.text
.globl _Cod2_ShotTraceStub
_Cod2_ShotTraceStub:
    pushad
    call _Cod2_ShotBegin
    popad
    pop dword ptr [_g_shotRet]
    mov eax, 0x44bf00
    call eax
    pushad
    call _Cod2_ShotEnd
    popad
    push dword ptr [_g_shotRet]
    ret
.globl _Cod2_EndLoadScriptsStub
_Cod2_EndLoadScriptsStub:
    pushad
    call _Cod2_BeforeEndLoadScripts
    popad
    push 0x45e280
    ret
.globl _Cod2_ShutdownGameStub
_Cod2_ShutdownGameStub:
    pushad
    call _Cod2_ShutdownGame
    popad
    push 0x4d9ce0
    ret
.globl _Cod2_CgameSnapStub
_Cod2_CgameSnapStub:
    push dword ptr [esp+8]
    push dword ptr [esp+8]
    mov eax, 0x4a4330
    call eax
    add esp, 8
    pushad
    call _Cod2_AfterSnapshot
    popad
    ret
.globl _Cod2_ComFrameStub
_Cod2_ComFrameStub:
    pushad
    call _Cod2_ComFrame
    popad
    push 0x44f0a0
    ret
.globl _Cod2_FastRestartStub
_Cod2_FastRestartStub:
    pushad
    call _Cod2_FastRestart
    mov [esp+28], eax
    popad
    test eax, eax
    jnz 5f
    push 1
    mov eax, 0x40ebf0
    call eax
    add esp, 4
    push 0x446f2a
    ret
5:  ret
.globl _Cod2_TouchItemFilter
_Cod2_TouchItemFilter:
    cmp byte ptr [ebx], 2
    jne 1f
    cmp byte ptr [_g_touchItemsOnly], 0
    je 4f
    pushad
    push ebx
    call _RemoteSkipItem
    add esp, 4
    mov byte ptr [_g_skipItem], al
    popad
    cmp byte ptr [_g_skipItem], 0
    jne 2f
4:  push 0x4e74f5
    ret
1:  cmp byte ptr [_g_touchItemsOnly], 0
    jne 2f
    push 0x4e7518
    ret
2:  push 0x4e75c3
    ret
.globl _Cod2_UsePickupFilter
_Cod2_UsePickupFilter:
    pushad
    push dword ptr [esp + 36]
    push ebx
    call _RemoteSkipUse
    add esp, 8
    mov [esp + 28], eax
    popad
    test eax, eax
    jnz 1f
    push ecx
    movzx eax, byte ptr [ebx + 0x116]
    push 0x5341a8
    ret
1:  ret
.globl _Cod2_FreeEntityRefs
_Cod2_FreeEntityRefs:
    pushad
    push ebp
    push ebx
    push edi
    push ecx
    call _FreeEntityRefs
    add esp, 16
    popad
    push 0x4d7bdb
    ret
.globl _Cod2_SwitchCommandStub
_Cod2_SwitchCommandStub:
    push dword ptr [esp+8]
    push ecx
    call _Cod2_SwitchCommand
    add esp, 8
    ret
.globl _Cod2_GameCommandStub
_Cod2_GameCommandStub:
    pushad
    push eax
    push ecx
    call _Cod2_GameCommand
    add esp, 8
    popad
    ret
.globl _Cod2_FreeDObjStub
_Cod2_FreeDObjStub:
    pushad
    push dword ptr [esp+32]
    push ecx
    call _Cod2_KeepDObj
    add esp, 8
    test eax, eax
    popad
    jnz 3f
    push edi
    movsx edi, word ptr [ecx*2 + 0x74a980]
    push 0x42f769
    ret
3:  ret
.att_syntax
)");
extern "C" void Cod2_FreeDObjStub();
extern "C" void Cod2_GameCommandStub();
extern "C" void Cod2_SwitchCommandStub();
extern "C" void Cod2_TouchItemFilter();
extern "C" void Cod2_UsePickupFilter();
extern "C" void Cod2_FreeEntityRefs();
extern "C" void Cod2_FastRestartStub();
extern "C" void Cod2_ComFrameStub();
extern "C" void Cod2_LocalThinkStub();
extern "C" void Cod2_ReliableStub();
extern "C" void Cod2_SnapshotStub();
extern "C" void Cod2_ReloadStub();
extern "C" void Cod2_CgameSnapStub();
extern "C" void Cod2_PrecacheEndStub();
extern "C" void Cod2_ShutdownGameStub();
extern "C" void Cod2_ShotTraceStub();
extern "C" void Cod2_EndLoadScriptsStub();
extern "C" void Cod2_NoDObjBounds();
extern "C" void Cod2_GetEntMatch();
extern "C" void Cod2_ActorAllocStub();
extern "C" void Cod2_ActorFieldStub();
extern "C" void Cod2_CompassIconStub();

// Antes de G_ShutdownGame (cambio de nivel, punto de control, error, salir): la memoria de los scripts sigue entre
// niveles, asi que los arboles armados aca (cuerpos en el host, DObj copiados del host en el que se une) se sueltan
// mientras sus XAnim siguen validos. Sin esto se perdian en cada nivel y en el segundo mapa el que se une se quedaba
// sin memoria ("failed memory allocation for script usage").
extern "C" void __cdecl Cod2_ShutdownGame()
{
    int freed = 0;
    for (int e = 0; e < MAX_ENTS; ++e)
        if (g_ownTree[e]) FreeClientDObj(e), ++freed;
    for (auto& t : g_bodyTree) t = nullptr;
    if (freed) Log("fin del nivel: %d arboles propios liberados", freed);
}

// Llamado desde G_InitGame: level.clients pasa a un arreglo de 4 y las entidades 0..3 quedan para jugadores.
extern "C" void __cdecl Cod2_SetupClients()
{
    memset(g_clients, 0, sizeof g_clients);
    *(uint8_t**)LEVEL_CLIENTS = g_clients;
    *(uint8_t**)SV_GAMECLIENTS = g_clients;
    *(int*)LEVEL_MAXCLIENTS = MAX_CLIENTS;
    for (int n = 0; n < MAX_CLIENTS; ++n) *(uint8_t**)(Entity(n) + GE_CLIENT) = GClient(n);
    *(int*)LEVEL_NUM_ENTITIES = MAX_CLIENTS;
    *(int*)SV_GENTITIES_NUM = MAX_CLIENTS;
    // mapa nuevo: los remotos vuelven a entrar. Se les avisa ya: hasta el "clic para empezar" el host no atiende la red
    // y, sin noticias en 20 s, el que se une se daria por desconectado.
    for (int n = 1; n < MAX_CLIENTS; ++n) {
        if (!g_remote[n].active) continue;
        if (g_role == HOST) SendRejoin(g_remote[n].addr, true);
        Log("host: jugador %d, que cargue %s", n + 1, MapName());
    }
    for (auto& r : g_remote) r.active = false;
    RestorePathInit();  // si un error corto un ClientConnect por la mitad
    g_waitJoin.at = 0;
    memset(g_rideDrop, 0, sizeof g_rideDrop);
    g_hostCarried = false;
    for (int n = 0; n < MAX_CLIENTS; ++n) g_bodyTree[n] = nullptr, g_bodyAnim[n] = -1;  // las tablas de DObj se vacian
    memset(g_ownTree, 0, sizeof g_ownTree);
    memset(g_downed, 0, sizeof g_downed);
    memset(g_rideParent, 0, sizeof g_rideParent);
    g_levelStart = GetTickCount();
    g_actorSince = 0;
    g_joined = false;
    g_staleLevel = false;
    g_mapLoadSince = 0;
    RegisterCommands();
    Log("G_InitGame: %d jugadores, level.clients en %p", MAX_CLIENTS, (void*)g_clients);
}

asm(R"(
.intel_syntax noprefix
.globl _Cod2_InitClientsStub
_Cod2_InitClientsStub:
    pushad
    call _Cod2_SetupClients
    popad
    ret
.att_syntax
)");
extern "C" void Cod2_InitClientsStub();

namespace {
bool Expect(uintptr_t addr, const char* bytes, size_t n)
{
    if (!memcmp((void*)addr, bytes, n)) return true;
    Log("ERROR: bytes inesperados en %08x", (unsigned)addr);
    return false;
}

void CallTo(uintptr_t at, void* target, int len)  // call rel32 + nops
{
    uint8_t patch[16] = {0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    *(int32_t*)(patch + 1) = (int32_t)((uintptr_t)target - (at + 5));
    hook::Write(at, patch, len);
}

void Install()
{
    if (!Expect(0x448eca, "\x68\x08\xaa\x00\x00", 5) || !Expect(0x448edd, "\x68\x08\xaa\x00\x00", 5) ||
        !Expect(INIT_CLIENTS_AT, "\x89\x2d\x2c\x24\x82\x00", 6) || !Expect(LOCAL_THINK_CALL, "\xe8\x65\xdf\x0d\x00", 5) ||
        !Expect(RELIABLE_CALL, "\xe8\x41\x4c\xfc\xff", 5) || !Expect(SNAPSHOT_CALL, "\xe8\x2a\x08\x00\x00", 5) ||
        !Expect(G_RUN_FRAME, "\xa1\x5c\x10\xc6\x01", 5) ||
        !Expect(CGAME_SNAP_CALL, "\xe8\xbd\x99\x05\x00", 5) ||
        !Expect(CL_DOBJ_FREE, "\x57\x0f\xbf\x3c\x4d\x80\xa9\x74\x00", 9))
        return;
    // guardado: puntero a cliente como indice+1 (WriteField1 0x4e0d3d, ReadField 0x4e1125) y numero de cliente
    // (G_LoadGame 0x4e4f7b); los tres comparan con 1
    struct { uintptr_t at; uint8_t max; } limits[] = {{0x4e0d3d, MAX_CLIENTS}, {0x4e1125, MAX_CLIENTS}, {0x4e4f7b, MAX_CLIENTS - 1}};
    for (auto& l : limits)
        if (Expect(l.at, l.at == 0x4e1125 ? "\x83\xfe\x01" : "\x83\xff\x01", 3)) hook::Write(l.at + 2, &l.max, 1);
    // G_FreeEntity devuelve a la lista libre toda entidad que no sea la 0 y G_Spawn la reusa: una entidad comun (un
    // avion, una granada) en el lugar 1..3 pasa por ClientEndFrame (G_RunFrame lo llama para las entidades en uso
    // menores que level.maxclients) y el juego se cae (0x4e804a). Las de los jugadores no vuelven a la lista.
    const uint8_t maxClients = MAX_CLIENTS;
    if (Expect(0x4d7ed9, "\x83\xf9\x01", 3)) hook::Write(0x4d7ed9 + 2, &maxClients, 1);
    // G_LoadGame arma la lista libre de nuevo desde la entidad 1 (mov edi, 1 / mov eax, &g_entities[1]): desde la 4
    if (Expect(0x4e4e99, "\xbf\x01\x00\x00\x00", 5) && Expect(0x4e4eae, "\xb8\xfc\x60\xb1\x01", 5)) {
        uint32_t first = MAX_CLIENTS, ent = (uint32_t)(uintptr_t)Entity(MAX_CLIENTS);
        hook::Write(0x4e4e99 + 1, &first, 4);
        hook::Write(0x4e4eae + 1, &ent, 4);
    }
    // G_LoadGame corta ("client mis-match in savegame") si la partida tiene un jugador que no esta conectado: en vez
    // del error se lo marca conectado (mov dword [esi+0x85c0], 2) y se carga; el remoto lo retoma al volver a entrar
    if (Expect(0x4e4faa, "\x68\x54\x39\x58\x00\x6a\x01\xe8\x3a\x78\xf4\xff\x83\xc4\x08", 15))
        hook::Write(0x4e4faa, "\xc7\x86\xc0\x85\x00\x00\x02\x00\x00\x00\x90\x90\x90\x90\x90", 15);
    // SV_Startup: svs.clients con lugar para 4 (malloc y memset)
    uint32_t size = MAX_CLIENTS * CLIENT_SIZE;
    hook::Write(0x448eca + 1, &size, 4);
    hook::Write(0x448edd + 1, &size, 4);
    CallTo(INIT_CLIENTS_AT, (void*)Cod2_InitClientsStub, 6);  // Cod2_SetupClients pone sv.num_entities
    CallTo(LOCAL_THINK_CALL, (void*)Cod2_LocalThinkStub, 5);
    CallTo(RELIABLE_CALL, (void*)Cod2_ReliableStub, 5);
    CallTo(SNAPSHOT_CALL, (void*)Cod2_SnapshotStub, 5);
    CallTo(CGAME_SNAP_CALL, (void*)Cod2_CgameSnapStub, 5);
    if (Expect(0x42edea, "\xe8\xb1\x02\x02\x00", 5)) CallTo(0x42edea, (void*)Cod2_ComFrameStub, 5);  // Com_Frame
    for (uintptr_t at : {0x53207b, 0x5320a3, 0x5320cb, 0x5320f3}) {  // "sw %i" y "offhand %i" (a todos y al cliente 0)
        int32_t rel = (int32_t)(0x44a3b0 - (at + 5));
        char want[5] = {'\xe8'};
        memcpy(want + 1, &rel, 4);
        if (Expect(at, want, 5)) CallTo(at, (void*)Cod2_SwitchCommandStub, 5);
    }
    if (Expect(0x4e5db5, "\xe8\xf6\x45\xf6\xff", 5)) CallTo(0x4e5db5, (void*)Cod2_SwitchCommandStub, 5);  // "sw %i"
    if (Expect(0x4e5dff, "\xe8\xac\x45\xf6\xff", 5)) CallTo(0x4e5dff, (void*)Cod2_SwitchCommandStub, 5);  // "offhand %i"
    if (Expect(0x4e7ecb, "\xe8\x40\x0f\x00\x00", 5)) CallTo(0x4e7ecb, (void*)Cod2_ReloadStub, 5);  // ver Cod2_ReloadForClient
    if (Expect(PRECACHE_END, "\x89\x35\x14\xf0\x9f\x00\x89\x35\x28\x05\xc6\x01", 12))
        CallTo(PRECACHE_END, (void*)Cod2_PrecacheEndStub, 12);  // fin de la precarga del nivel
    // ingameopen / ingameclose (scripts de menu: ESC en el menu de pausa) miran cl_paused por nombre: en coop el menu
    // no pausa, asi que miran ui_coop2_paused (fuera de coop vale lo mismo que cl_paused, ver MenuPause)
    static const char kUiPaused[] = "ui_coop2_paused";
    for (uintptr_t at : {(uintptr_t)0x4c82b4, (uintptr_t)0x4c8344})
        if (Expect(at, "\x68\x2c\x12\x57\x00", 5)) {
            uint32_t p = (uint32_t)(uintptr_t)kUiPaused;
            hook::Write(at + 1, &p, 4);
        }
    if (Expect(0x5313db, "\xe8\x20\xab\xf1\xff", 5)) CallTo(0x5313db, (void*)Cod2_ShotTraceStub, 5);  // traza de las balas
    if (Expect(0x4d9994, "\xe8\x17\x86\x05\x00", 5) && Expect(0x4d9a22, "\xe8\x89\x85\x05\x00", 5))
        for (uintptr_t at : {(uintptr_t)0x4d9994, (uintptr_t)0x4d9a22})
            CallTo(at, (void*)Cod2_InitWeapons, 5);  // G_InitGame -> tabla de armas
    if (Expect(0x4eb551, "\xe8\x2a\x2d\xf7\xff", 5))
        CallTo(0x4eb551, (void*)Cod2_EndLoadScriptsStub, 5);  // GScr_LoadScripts -> Scr_EndLoadScripts
    if (Expect(SHUTDOWN_GAME_CALL, "\xe8\x2a\x13\x09\x00", 5))
        CallTo(SHUTDOWN_GAME_CALL, (void*)Cod2_ShutdownGameStub, 5);  // SV_ShutdownGameProgs -> G_ShutdownGame
    // En el que se une la tabla de DObj es la del host, pero los trazos del movimiento local (ClientThink) cruzan las
    // entidades de su propio nivel congelado: los limites del DObj de una entidad (0x4481c0, EAX = entidad, EDX/ECX =
    // min/max) leen sin mirar si hay DObj y el juego se caia (0x4481e1) cuando el host ya no tenia esa entidad. Sin DObj:
    // limites vacios (je al relleno de int3 en 0x448205, de ahi jmp a Cod2_NoDObjBounds).
    if (Expect(0x4481cf, "\x74\x0d", 2) && Expect(0x448205, "\xcc\xcc\xcc\xcc\xcc", 5)) {
        uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_NoDObjBounds - (0x448205 + 5));
        hook::Write(0x448205, jmp, 5);
        hook::Write(0x4481cf, "\x74\x34", 2);
    }
    // getent (0x4fa090) corta el hilo del script si encuentra dos entidades: animscripts\init.gsc hace
    // level.player = getent("player", "classname") con el primer soldado del nivel, y si un remoto ya entro (se une en
    // "clic para empezar") level.player queda sin definir y el nivel se rompe (en duhoc_assault no se baja del bote).
    // Los remotos (entidades 1..3, MAX_CLIENTS = 4 en Cod2_GetEntMatch) no cuentan para getent: el script ve un jugador.
    if (Expect(0x4fa0f6, "\x0f\xb7\xd0\x3b\xd5\x75\x1e", 7)) {
        uint8_t jmp[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_GetEntMatch - (0x4fa0f6 + 5));
        hook::Write(0x4fa0f6, jmp, 7);
    }
    if (Expect(0x4fc671, "\xe8\x5a\x02\x00\x00", 5) && Expect(0x4fc68c, "\xe8\x3f\x02\x00\x00", 5))  // ver Cod2_NoActorRoom
        CallTo(0x4fc671, (void*)Cod2_ActorAllocStub, 5), CallTo(0x4fc68c, (void*)Cod2_ActorAllocStub, 5);
    if (Expect(0x4c13d1, "\xe8\x3a\xef\xfe\xff", 5) && Expect(0x4c1449, "\xe8\xc2\xee\xfe\xff", 5))  // ver Cod2_CompassIcon
        CallTo(0x4c13d1, (void*)Cod2_CompassIconStub, 5), CallTo(0x4c1449, (void*)Cod2_CompassIconStub, 5);
    // Campo de soldado leido en algo que no es un soldado (0x4f9d1d): da "undefined". melee.gsc compara la postura del
    // enemigo (enemy.anim_pose, campo 0x26) salvo que sea level.player, y con un remoto de enemigo llenaba la pantalla
    // del host de errores de script (issue #34). Para un jugador se contesta su postura, como getstance (0x4ee37c).
    if (Expect(0x4f9d1d, "\x8b\x89\x00\x01\x00\x00\x85\xc9\x74\x74", 10)) {
        uint8_t jmp[10] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_ActorFieldStub - (0x4f9d1d + 5));
        hook::Write(0x4f9d1d, jmp, 10);
    }
    // clearTurretTarget cortaba el script con "Can't clear target on player's vehicle" si lo usa un jugador: el script
    // del flak 88 (_vehicledrive.gsc) la llama cuando el que se sube no es level.player (issue #34). Ahi no hace nada.
    if (Expect(0x514200, "\x68\xa0\xc5\x58\x00", 5)) hook::Write(0x514200, "\xeb\x53", 2);
    if (Expect(0x446f20, "\x6a\x01\xe8\xc9\x7c\xfc\xff", 7)) {  // fast_restart -> Cod2_FastRestart
        uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_FastRestartStub - (0x446f20 + 5));
        hook::Write(0x446f20, jmp, 5);
    }
    if (Expect(0x4e74f0, "\x80\x3b\x02\x75\x23", 5)) {  // paso de toques: con remotos solo objetos (HostRemoteTouch)
        uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_TouchItemFilter - (0x4e74f0 + 5));
        hook::Write(0x4e74f0, jmp, 5);
    }
    if (Expect(0x5341a0, "\x51\x0f\xb6\x83\x16\x01\x00\x00", 8)) {  // agarrar con F: armas del mapa solo el host
        uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_UsePickupFilter - (0x5341a0 + 5));
        hook::Write(0x5341a0, jmp, 5);
    }
    if (Expect(0x4d7ba4, "\x38\x1d\xa4\x5f\xb1\x01", 6)) {  // G_FreeEntity: limpiar referencias en todos los jugadores
        uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_FreeEntityRefs - (0x4d7ba4 + 5));
        hook::Write(0x4d7ba4, jmp, 5);
    }
    if (Expect(0x447740, "\x83\xf9\xff\x75\x11", 5)) {  // SV_GameSendServerCommand -> Cod2_GameCommand
        uint8_t jmp[5] = {0xE9, 0, 0, 0, 0};
        *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_GameCommandStub - (0x447740 + 5));
        hook::Write(0x447740, jmp, 5);
    }
    g_runFrame = (int(__cdecl*)(int, int))hook::Inline(G_RUN_FRAME, (void*)Cod2_RunFrame, 5);
    if (Expect(0x42c000, "\x53\x56\x8b\x74\x24\x0c", 6))
        g_printMessage = (PrintMessageFn)hook::Inline(0x42c000, (void*)Cod2_PrintMessage, 6);  // ver Cod2_PrintMessage
    if (Expect(G_DAMAGE, "\x83\xec\x20\x53\x55", 5)) g_gDamage = (GDamageFn)hook::Inline(G_DAMAGE, (void*)Cod2_GDamage, 5);
    uint8_t jmp[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};  // DObj_Free -> Cod2_FreeDObjStub
    *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Cod2_FreeDObjStub - (CL_DOBJ_FREE + 5));
    hook::Write(CL_DOBJ_FREE, jmp, 9);
    Log("parches puestos (svs.clients x%d, G_InitGame, red)", MAX_CLIENTS);
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        char p[MAX_PATH];
        GetModuleFileNameA(self, p, MAX_PATH);
        // pruebas con varios que se unen en la misma PC (tools/run2.ps1 join3/join4: fs_homepath ...\join3)
        const char* cl = GetCommandLineA();
        const char* j = strstr(cl, "\\join");
        char name[32] = "cod2coop.log";
        if (strstr(cl, "coop2join"))
            snprintf(name, sizeof name, j && j[5] >= '3' && j[5] <= '9' ? "cod2coop_join%c.log" : "cod2coop_join.log",
                     j ? j[5] : 0);
        strcpy(strrchr(p, '\\') + 1, name);
        // el de la vez anterior queda como *_previous.log: si el juego se cerro, el jugador todavia lo puede mandar
        char prev[MAX_PATH];
        snprintf(prev, sizeof prev, "%.*s_previous.log", (int)(strrchr(p, '.') - p), p);
        MoveFileExA(p, prev, MOVEFILE_REPLACE_EXISTING);
        g_log = fopen(p, "w");
        SYSTEMTIME t;
        GetLocalTime(&t);
        Log("CoD2 Coop %s (%04d-%02d-%02d)", COOP_VERSION, t.wYear, t.wMonth, t.wDay);
        strcpy(g_cmdFile, p);
        strcpy(strrchr(g_cmdFile, '.'), ".cmd");
        steam::log = Log;
        Install();
    }
    return TRUE;
}
