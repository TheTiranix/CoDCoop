// Nucleo del coop (codcoop_core.dll, recargable en caliente por ddraw.dll):
// el host corre la campaña y los demas se conectan como clientes 1..3 de su servidor.
// Transporte UDP propio (el exe solo tiene loopback) + canal de control para lo que el SP
// comparte por memoria entre servidor y cliente (gamestate, estados de entidad, DObj, animaciones).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <vector>
#include "api.h"
#include "game.h"
#include "hook.h"
#include "steam.h"
#include "lobby.h"
#include "compass.h"

static const CoreApi* g_api;

void Log(const char* fmt, ...)
{
    char b[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (g_api) g_api->logLine(b);
}

// linea de estado de la ventana "Cooperativo" del menu (ui/coop_popmenu.menu la muestra)
void CoopStatus(const char* fmt, ...)
{
    char b[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    g::Cvar_Set("ui_coop_status", b);
}

// VM_Call: EAX = vm, 13 argumentos en la pila (ver game.h GameCall). Las direcciones que usan los asm de este
// archivo estan en variables (CoD1 o UO).
extern "C" {
uintptr_t g_addrVMCall = g::A(0x44f270, 0x451570), g_addrAnimKnob = g::A(0x47d8b0, 0x4823e0),
          g_addrAnimUpdate = g::A(0x47ccd0, 0x4817c0), g_addrCgSyscalls = g::A(0x401a50, 0x401b80);
int g_cgEntityTrap = (int)g::A(0xf8, 0xfa);  // trap del cgame que devuelve el entityState del servidor
}
asm(R"(
.intel_syntax noprefix
.globl _CallVM
_CallVM:
    push esi
    push edi
    mov eax, [esp+12]
    mov esi, [esp+16]
    sub esp, 52
    mov edi, esp
    mov ecx, 13
    rep movsd
    call dword ptr [_g_addrVMCall]
    add esp, 52
    pop edi
    pop esi
    ret
.att_syntax
)");

namespace {

constexpr uint32_t CTRL = 0xFFFFFFFE;  // prefijo de nuestros paquetes; el motor usa -1 (sin conexion) o una secuencia
enum : uint8_t { M_JOIN = 'J', M_ACCEPT = 'A', M_FULL = 'F', M_CS = 'C', M_CSDONE = 'G', M_ENTS = 'E', M_DOBJ = 'D', M_ANIM = 'N',
                 M_DOWNED = 'W', M_RELOAD = 'R', M_MAP = 'M', M_PING = 'P', M_BYE = 'B' };
constexpr int ANIM_STATE = 22;  // estado cliente de un XAnimInfo: +0x1c(4) +0x24(2) +0x28..+0x37(16)
constexpr int MAX_PACKET = 1400;

enum Role { NONE, HOST, JOINER };

// host: por slot remoto
struct Remote {
    bool active;
    sockaddr_in addr;
    uint8_t lastEnt[g::MAX_GENTITIES][g::ENTSTATE_MAX];
    DWORD lastSent[g::MAX_GENTITIES];
    uint32_t dobjSig[g::MAX_GENTITIES];  // ultima forma de DObj mandada (0 = sin DObj)
    DWORD dobjSent[g::MAX_GENTITIES];
};

// Todo lo que tiene que sobrevivir a una recarga del nucleo. La memoria la guarda ddraw.dll; si cambia
// el tamaño o STATE_VERSION, el cargador la pone en cero (se pierde la conexion).
constexpr uint32_t STATE_VERSION = 4;
struct State {
    int role;
    SOCKET sock;
    Remote remote[g::MAX_CLIENTS];  // host
    bool god[g::MAX_CLIENTS];       // prueba: vida al maximo
    sockaddr_in host;               // joiner
    DWORD lastJoinTry;
    bool joined, frozen;
    int slot;
    int frozenTime;
    char hostMap[64];
    uint8_t* ownTree[g::MAX_GENTITIES];  // arboles de animacion creados por nosotros
    uint8_t* bodyTree[g::MAX_CLIENTS];   // host: arbol del cuerpo del jugador n (0 = sin cuerpo)
    bool downed[g::MAX_CLIENTS];         // host: caido esperando que lo levanten
    float reviveTime[g::MAX_CLIENTS];    // host: segundos que un compañero lleva levantandolo
    char cs[g::MAX_CONFIGSTRINGS][1024];
    uint64_t steamPeer[steam::MAX_PEERS];  // amigos de Steam detras de las direcciones falsas (steam::Addr)
};
State* S;

struct ModelEntry {  // lo que recibe Com_ServerDObjCreate (0x476e00 resuelve tag -> hueso padre); CoD1 sin `extra`
    void* model;
    const char* tag;
    uint16_t flags;
    uint16_t pad;
    int extra;  // UO: distinto de 0 marca el modelo en la mascara DObj+0x18
};
void DObjCreate(const ModelEntry* models, int num, void* tree, int ent, int u12)
{
    if (g::uo) return g::Com_ServerDObjCreate((void*)models, num, tree, ent, u12);
    uint8_t packed[8][12];
    for (int k = 0; k < num && k < 8; ++k) memcpy(packed[k], &models[k], 12);
    g::Com_ServerDObjCreate(packed, num, tree, ent, u12);
}
void ReleaseInfo(uint8_t* tree, uint16_t* slot)
{
    g::XAnimFreeInfo(tree, *slot);
    *slot = 0;
}

int BrokenPathLists(int* lists = nullptr);
void JoinerLeave(const char* why);

// diagnostico: contadores que se vuelcan al log cada 5 s
int g_statSnaps, g_statEnts, g_statRecv, g_statCtrl;
void StatsTick()
{
    static DWORD last;
    if (GetTickCount() - last < 5000) return;
    last = GetTickCount();
    if (S->role == HOST) {
        static int lastBad;
        int bad = BrokenPathLists();
        if (bad != lastBad) Log("listas de caminos rotas: %d -> %d", lastBad, bad);
        lastBad = bad;
    }
    if (g_statSnaps || g_statEnts || g_statRecv || g_statCtrl) {
        Log("stats 5s: snaps=%d ents=%d recv=%d ctrl=%d cls.state=%d serverMsgSeq=%d cl.snap(time=%d num=%d)", g_statSnaps,
            g_statEnts, g_statRecv, g_statCtrl, g::cls_state, g::clc_serverMessageSequence, g::cl_snapServerTime, g::cl_snapNum);
        if (uint8_t* cg = (uint8_t*)GetModuleHandleA(g::CgameDll())) {
            uint8_t* snap = *(uint8_t**)(cg + g::A(0x10b8ac, 0x25954c));  // cg.snap
            Log("  cgame %p: cg.snap=%p serverTime=%d nextSnap=%p", cg, snap, snap ? *(int*)(snap + 4) : -1,
                *(void**)(cg + g::A(0x10b8a8, 0x259548)));
        }
    }
    g_statSnaps = g_statEnts = g_statRecv = g_statCtrl = 0;
}

bool OpenSocket(int port)
{
    if (S->sock != INVALID_SOCKET) return true;
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    S->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    u_long nb = 1;
    ioctlsocket(S->sock, FIONBIO, &nb);
    int buf = 1 << 20;
    setsockopt(S->sock, SOL_SOCKET, SO_RCVBUF, (char*)&buf, sizeof buf);
    setsockopt(S->sock, SOL_SOCKET, SO_SNDBUF, (char*)&buf, sizeof buf);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    if (bind(S->sock, (sockaddr*)&a, sizeof a) != 0) {
        Log("bind %d fallo: %d", port, WSAGetLastError());
        closesocket(S->sock);
        S->sock = INVALID_SOCKET;
        return false;
    }
    Log("socket UDP en puerto %d", port);
    return true;
}

netadr_t ToNet(const sockaddr_in& a)
{
    netadr_t n{};
    n.type = NA_IP;
    memcpy(n.ip, &a.sin_addr, 4);
    n.port = a.sin_port;
    return n;
}

sockaddr_in ToSock(const netadr_t& n)
{
    sockaddr_in a{};
    a.sin_family = AF_INET;
    memcpy(&a.sin_addr, n.ip, 4);
    a.sin_port = n.port;
    return a;
}

// Simulacion de internet (2.8): `coopnet <ms> <perdida%>` -> cvars coop_simlag / coop_simloss. Todo lo que este
// juego manda sale con ese retraso y se pierde con esa probabilidad (para ida y vuelta, en los dos juegos).
struct Delayed {
    DWORD due;
    sockaddr_in to;
    std::vector<uint8_t> data;
};
std::deque<Delayed> g_delayed;

int CvarInt(const char* name)
{
    uint8_t* v = g::Cvar_FindVar(name);
    return v ? *(int*)(v + 0x20) : 0;
}

// por UDP, o por Steam si es la direccion falsa de un amigo de Steam
void RawSend(const sockaddr_in& to, const void* data, int len)
{
    if (steam::IsAddr(to)) steam::Send(steam::IdOf(S->steamPeer, to), data, len);
    else sendto(S->sock, (const char*)data, len, 0, (const sockaddr*)&to, sizeof to);
}

void FlushDelayed(bool all = false)
{
    DWORD now = GetTickCount();
    while (!g_delayed.empty() && (all || (int)(now - g_delayed.front().due) >= 0)) {
        const Delayed& d = g_delayed.front();
        RawSend(d.to, d.data.data(), (int)d.data.size());
        g_delayed.pop_front();
    }
}

void SendTo(const sockaddr_in& to, const void* data, int len)
{
    int lag = CvarInt("coop_simlag"), loss = CvarInt("coop_simloss");
    if (loss > 0 && rand() % 100 < loss) return;
    if (lag <= 0) {
        FlushDelayed(true);  // si se acaba de apagar, primero lo que quedo en la cola
        RawSend(to, data, len);
        return;
    }
    g_delayed.push_back({GetTickCount() + lag, to, std::vector<uint8_t>((const uint8_t*)data, (const uint8_t*)data + len)});
    FlushDelayed();
}

// Paquete de control: [CTRL][tipo][datos]
struct Writer {
    uint8_t buf[MAX_PACKET + 64];
    int len = 0;
    explicit Writer(uint8_t type) { Put(&CTRL, 4); buf[len++] = type; }
    void Put(const void* p, int n) { memcpy(buf + len, p, n); len += n; }
    template <class T> void Put(T v) { Put(&v, sizeof v); }
};

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    template <class T> T Get()
    {
        T v{};
        if (p + sizeof v <= end) memcpy(&v, p, sizeof v);
        p += sizeof v;
        return v;
    }
    bool Ok() const { return p <= end; }
};

const char* SafeStr(const void* p)
{
    return p && !IsBadReadPtr(p, 4) ? (const char*)p : "?";
}

// ---------- host ----------

int FindSlot(const sockaddr_in& from)
{
    for (int n = 1; n < g::MAX_CLIENTS; ++n)
        if (S->remote[n].active && S->remote[n].addr.sin_addr.s_addr == from.sin_addr.s_addr &&
            S->remote[n].addr.sin_port == from.sin_port)
            return n;
    return -1;
}

// ---------- lobby (src/lobby.h) ----------
// El host atiende M_JOIN tambien sin partida (en el menu): anota al que pide y le contesta con la lista (M_LOBBY).
// Cuando el host ya tiene partida, el reintento de M_JOIN de cada uno recibe M_MAP como siempre y entra solo. La
// lista no va en State: si se recarga el nucleo se vuelve a armar con los reintentos.
lobby::List g_lobby;  // host: los que esperan en el menu y los que ya entraron, con su nombre
bool g_lobbyDirty;    // host: mandar la lista ya (alguien entro o se fue)
bool g_lobbyUi;       // la ventana Cooperativo muestra la lista (ui_coop_lobby 1)
int g_lobbySaid;      // cantidad ya anotada en el registro

// nombre propio para M_JOIN y la lista: el de Steam; sin Steam vacio ("Host" / "Player N" en pantalla)
void MyName(char out[lobby::NAME])
{
    char raw[64] = "";
    if (steam::up) steam::Latin1(steam::Name(steam::MyId()), raw, sizeof raw);
    lobby::CleanName(raw, out);
}

// M_JOIN termina en mapa + 0 + nombre + 0 (el nombre puede faltar); r apunta al mapa
const char* JoinName(const Reader& r)
{
    const uint8_t* z = r.p < r.end ? (const uint8_t*)memchr(r.p, 0, r.end - r.p) : nullptr;
    if (!z || z + 1 >= r.end || r.end[-1]) return "";
    return (const char*)z + 1;
}

void ShowLobby(const char (*names)[lobby::NAME], int count)
{
    g::Cvar_Set("ui_coop_lobby", "1");
    for (int i = 0; i < lobby::MAX_PLAYERS; ++i) {
        char var[32];
        snprintf(var, sizeof var, "ui_coop_player%d", i + 1);
        if (strcmp(g::CvarString(var), i < count ? names[i] : "")) g::Cvar_Set(var, i < count ? names[i] : "");
    }
    g_lobbyUi = true;
}
void ClearLobbyUi()
{
    g_lobbySaid = 0;
    if (!g_lobbyUi) return;
    g::Cvar_Set("ui_coop_lobby", "0");
    for (int i = 1; i <= lobby::MAX_PLAYERS; ++i) {
        char var[32];
        snprintf(var, sizeof var, "ui_coop_player%d", i);
        g::Cvar_Set(var, "");
    }
    g_lobbyUi = false;
}

// host sin partida: M_JOIN entra al lobby (lleno: M_FULL)
void HostLobbyJoin(const sockaddr_in& from, const char* name)
{
    if (!g_lobby.Touch(from, name, GetTickCount())) {
        Writer w(M_FULL);
        SendTo(from, w.buf, w.len);
        return;
    }
    g_lobbyDirty = true;
}

// host, cada 1 s (o ya si cambio algo): vence a los que no dan noticias (5 s sin partida; 60 s con partida, porque
// mientras cargan el mapa no mandan nada) y manda la lista a todos
void HostLobbyTick()
{
    static DWORD last;
    DWORD now = GetTickCount();
    if (!g_lobbyDirty && now - last < 1000) return;
    last = now;
    g_lobbyDirty = false;
    for (int n = 1; n < g::MAX_CLIENTS; ++n)
        if (S->remote[n].active) g_lobby.Touch(S->remote[n].addr, nullptr, now);
    g_lobby.Expire(now, g::sv_state ? 60000 : 5000);  // 1 = cargando el mapa: tambien 60 s
    char names[lobby::MAX_PLAYERS][lobby::NAME], mine[lobby::NAME];
    MyName(mine);
    lobby::Display(mine, 0, names[0]);
    for (int i = 0; i < g_lobby.n; ++i) lobby::Display(g_lobby.e[i].name, i + 1, names[i + 1]);
    int count = 1 + g_lobby.n;
    Writer w(lobby::M_LOBBY);
    uint8_t body[1 + lobby::MAX_PLAYERS * lobby::NAME];
    int len = lobby::Pack(body, sizeof body, names, count);
    if (len > 0) w.Put(body, len);
    for (int i = 0; i < g_lobby.n && len > 0; ++i) SendTo(g_lobby.e[i].addr, w.buf, w.len);
    ShowLobby(names, count);
    if (count != g_lobbySaid) Log("lobby: %d jugadores", count), g_lobbySaid = count;
}

// el que se une: la lista del host
void JoinerLobby(const Reader& r)
{
    char names[lobby::MAX_PLAYERS][lobby::NAME];
    int count = lobby::Unpack(r.p, int(r.end - r.p), names);
    if (count < 1) return;
    ShowLobby(names, count);
    if (count == g_lobbySaid) return;
    g_lobbySaid = count;
    Log("lobby: el host dice %d jugadores", count);
    if (!S->joined) CoopStatus("In the lobby (%d players). Waiting for the host to start a mission.", count);
}

// M_CS en varios paquetes y M_CSDONE con cuantos configstrings con texto son: si al remoto le falta alguno (UDP)
// no entra y su reintento de M_JOIN (cada 1 s) hace que se mande todo de nuevo; junta lo que llega de cada vez.
void SendGamestate(int n)
{
    const sockaddr_in& to = S->remote[n].addr;
    Writer w(M_CS);
    uint16_t packets = 0, strings = 0;
    for (int i = 0; i < g::MAX_CONFIGSTRINGS; ++i) {
        const char* s = g::ConfigString(i);
        int l = (int)strlen(s);
        if (!l) continue;
        ++strings;
        if (l > 1000) l = 1000;  // shortcut: los configstrings del SP no pasan de 1 KB, si aparece uno mas largo se trunca
        if (w.len + 4 + l > MAX_PACKET) {
            SendTo(to, w.buf, w.len);
            ++packets;
            w = Writer(M_CS);
        }
        w.Put<uint16_t>((uint16_t)i);
        w.Put<uint16_t>((uint16_t)l);
        w.Put(s, l);
    }
    SendTo(to, w.buf, w.len);
    ++packets;
    Writer done(M_CSDONE);
    done.Put<uint16_t>(strings);
    SendTo(to, done.buf, done.len);
    Log("host: gamestate para el jugador %d: %d configstrings en %d partes", n, strings, packets);
}

// ClientSpawn (gamex86 0x14900) borra el gclient y no vuelve a poner ps.clientNum (+0x9c): en el SP
// siempre era 0. Con 0, Pmove se choca con su propia entidad (allsolid) y el jugador no se mueve.
void FixClientNum(int n)
{
    if (uint8_t* ps = g::PlayerState(n)) *(int*)(ps + g::PS_CLIENTNUM) = n;
}

// El script de la mision solo arma a level.player: si un remoto no tiene armas (al entrar o al
// reaparecer) recibe el mismo equipo que el host. ps: arma actual, ammo[64], cargador[64], bits de armas, ranuras
// (en UO 128 armas; ver giveweapon gamex86 RVA 0x15020 / UO 0x16c10 y game.h PS_*).
// arma de vehiculo (clase 6 ametralladora / 7 cañon del tanque): no se copia ni cuenta como arma en la mano
bool VehicleWeapon(int w)
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    uint8_t** defs = game ? *(uint8_t***)(game + g::G_WEAPONDEFS) : nullptr;
    if (!defs || w <= 0 || w >= g::MAX_WEAPONS || !defs[w]) return false;
    return g::VehicleClass(*(int*)(defs[w] + g::WD_CLASS));
}

void GiveHostLoadout(int n)
{
    uint8_t* host = g::PlayerState(0);
    if (!host) return;
    uint8_t* ps = g::PlayerState(n);
    if (*(int*)(ps + g::PS_WEAPON) || !*(int*)(host + g::PS_WEAPON)) return;  // ya tiene un arma en la mano, o el host tampoco
    if (VehicleWeapon(*(int*)(host + g::PS_WEAPON))) return;                 // el host va en el tanque: ver HostVehicles
    bool none = true;
    for (int i = 0; i < g::MAX_WEAPONS / 32; ++i) none &= !((uint32_t*)(ps + g::PS_WEAPONS))[i];
    if (none) memcpy(ps + g::PS_AMMO, host + g::PS_AMMO, g::PS_LOADOUT_END - g::PS_AMMO);
    *(int*)(ps + g::PS_WEAPON) = *(int*)(host + g::PS_WEAPON);
    Log("jugador %d: recibe el equipo del host (arma %d)", n, *(int*)(ps + g::PS_WEAPON));
}

// Armas que el nivel registro (sus modelos estan cargados): gamex86 +0x12eea0 itemRegistered[arma] (arma =
// item), WeaponDef en *(+0x125650) (cantidad +0x12564c): +4 nombre, +0x74 clase (6/7 no se dan, como en
// giveweapon), +0x198 municion maxima, +0x1a0 indice de municion. ps: +0xf4 municion, +0x2f4 armas (64 bits).
// Devuelve la primera aliada que encuentre, si no cualquiera; 0 si no hay.
int PickLoadedWeapon(uint8_t* game)
{
    uint8_t** defs = *(uint8_t***)(game + g::G_WEAPONDEFS);
    int count = *(int*)(game + g::G_NUMWEAPONS), *registered = (int*)(game + g::G_ITEMREGISTERED);
    static const char* const kPreferred[] = {"ppsh", "mosin", "thompson", "bar", "m1garand", "m1carbine", "sten",
                                             "enfield", "mp40", "mp44", "kar98k", ""};
    for (const char* want : kPreferred)
        for (int w = 1; w <= count && w < g::MAX_WEAPONS; ++w) {
            if (!registered[w] || !defs[w]) continue;
            int cls = *(int*)(defs[w] + g::WD_CLASS);
            const char* name = SafeStr(*(char**)(defs[w] + 4));
            if (!g::VehicleClass(cls) && strstr(name, want)) return w;
        }
    return 0;
}

// como giveweapon (gamex86 0x15020): 0x2000b3e0 lugar libre (ECX arma, EDX ps), 0x2000b000 dar (EAX arma, ESI ps),
// 0x2001a940 municion (EAX ent; arma, cantidad, llenar cargador). Ademas la pone en la mano.
void GiveWeapon(uint8_t* game, int n, int w)
{
    uint8_t* ent = g::Entity(n);
    uint8_t* ps = *(uint8_t**)(ent + g::GE_CLIENT);
    uint8_t* def = (*(uint8_t***)(game + g::G_WEAPONDEFS))[w];
    int slot, ecx = w;
    uint8_t* edx = ps;
    asm volatile("call *%3" : "=a"(slot), "+c"(ecx), "+d"(edx) : "r"(game + g::G_WEAPON_SLOT) : "memory");
    if (!slot) {
        Log("jugador %d: sin lugar para el arma %d", n, w);
        return;
    }
    int eax = w;
    uint8_t* esi = ps;
    if (g::uo)  // UO: el arma va en la pila
        asm volatile("push %0\n\tcall *%2\n\tadd $4, %%esp" : "+a"(eax), "+S"(esi) : "r"(game + g::G_WEAPON_GIVE) : "ecx", "edx", "memory");
    else
        asm volatile("call *%2" : "+a"(eax), "+S"(esi) : "r"(game + g::G_WEAPON_GIVE) : "ecx", "edx", "memory");
    int amount = *(int*)(def + g::WD_MAXAMMO) - *(int*)(ps + g::PS_AMMO + *(int*)(def + g::WD_AMMOINDEX) * 4);
    if (amount > 0) {
        uint8_t* a = ent;
        asm volatile("push %3\n\tpush %2\n\tpush %1\n\tcall *%4\n\tadd $12, %%esp"
                     : "+a"(a)
                     : "g"(w), "g"(amount), "g"(1), "r"(game + g::G_ADD_AMMO)
                     : "ecx", "edx", "memory");
    }
    *(int*)(ps + g::PS_WEAPON) = w;
    Log("jugador %d: recibe el arma %s (%d)", n, SafeStr(*(char**)(def + 4)), w);
}

// Equipo de un jugador: arma en la mano y la parte del ps que tocan giveweapon/takeweapon (municion, cargadores, bits
// de armas, ranuras). Ver UseTriggerBy.
struct Loadout {
    int weapon;
    uint8_t data[0x420];  // UO: 0x534 - 0x11c
};
int LoadoutBytes() { return g::PS_LOADOUT_END - g::PS_AMMO; }
void ReadLoadout(const uint8_t* ps, Loadout& l)
{
    l.weapon = *(const int*)(ps + g::PS_WEAPON);
    memcpy(l.data, ps + g::PS_AMMO, LoadoutBytes());
}
void WriteLoadout(uint8_t* ps, const Loadout& l)
{
    *(int*)(ps + g::PS_WEAPON) = l.weapon;
    memcpy(ps + g::PS_AMMO, l.data, LoadoutBytes());
}
bool HasWeapon(const Loadout& l, int w)
{
    return w > 0 && w < g::MAX_WEAPONS && (((const uint32_t*)(l.data + g::PS_WEAPONS - g::PS_AMMO))[w / 32] >> (w % 32) & 1);
}
int NewWeapon(const Loadout& before, const Loadout& after)  // la primera arma que no tenia, o 0
{
    for (int w = 1; w < g::MAX_WEAPONS; ++w)
        if (HasWeapon(after, w) && !HasWeapon(before, w)) return w;
    return 0;
}

// Un remoto usa un disparador (ver UseTriggerBy): el host lleva el equipo del remoto hasta el final del frame del
// servidor (los scripts que esperan "trigger" corren en G_RunFrame, despues). Despues el script puede seguir un rato
// (cajas de Panzerfaust: si ya tenia uno se lo saca, "wait 0.1" y se lo vuelve a dar) y eso cae en el host: lo que
// el host gane en ese rato va al remoto.
struct UseGive {
    int n;
    bool swapped;  // el host tiene puesto el equipo del remoto
    int swapTime;  // sv_time al usarlo: el script corre en el proximo frame del servidor, no antes (issue #11)
    int hostSelect;  // cg_weaponSelect del host: switchToWeapon del script la cambia (son las cvars del host)
    DWORD until;
    Loadout host, mine;
} g_useGive;

// coopnet <ms> [perdida%] -> simula internet en lo que manda este juego (0 = normal)
void Cmd_CoopNet()
{
    if (g::cmd_argc < 2) {
        g::Com_Printf("coopnet <ms> [loss%%]  (now: %d ms, %d %%)\n", CvarInt("coop_simlag"), CvarInt("coop_simloss"));
        return;
    }
    g::Cvar_Set("coop_simlag", g::Argv(1));
    g::Cvar_Set("coop_simloss", g::cmd_argc > 2 ? g::Argv(2) : "0");
    Log("coopnet: %d ms de retraso, %d %% de perdida", CvarInt("coop_simlag"), CvarInt("coop_simloss"));
}

// prueba: coopweapons -> armas que el nivel registro
void Cmd_CoopWeapons()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game) return;
    uint8_t** defs = *(uint8_t***)(game + g::G_WEAPONDEFS);
    int count = *(int*)(game + g::G_NUMWEAPONS), *registered = (int*)(game + g::G_ITEMREGISTERED);
    for (int w = 1; w <= count && w < g::MAX_WEAPONS; ++w)
        if (defs[w] && registered[w])
            Log("arma %d: %s clase %d mundo %s", w, SafeStr(*(char**)(defs[w] + 4)), *(int*)(defs[w] + g::WD_CLASS),
                SafeStr(*(char**)(defs[w] + g::WD_WORLDMODEL)));
    Log("arma elegida para pasajeros: %d", PickLoadedWeapon(game));
}

// prueba: coopgive <n> <arma> -> el jugador n recibe esa arma (numero de coopweapons) y la pone en la mano
void Cmd_CoopGive()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    int n = atoi(g::Argv(1)), w = atoi(g::Argv(2));
    if (game && n >= 0 && n < g::MAX_CLIENTS && g::svs_clients && *(int*)(g::Client(n) + g::CL_STATE) == 1 && w > 0)
        GiveWeapon(game, n, w);
}

// Brazos en primera persona (ps+0xac viewmodelIndex): el script del nivel hace setviewmodel solo al jugador 0 y el
// remoto queda con el de por defecto (viewmodel_hands_us), que el nivel no cargo y se ve blanco.
void CopyHostViewmodel(int n)
{
    if (uint8_t* ps = g::PlayerState(n)) *(int*)(ps + g::PS_VIEWMODEL) = *(int*)(g::PlayerState(0) + g::PS_VIEWMODEL);
}

// Brujula: el cgame dibuja a los aliados de la IA desde una tabla de 32 lugares (cgame+0x12601c, 16 bytes c/u: hora,
// x, y, rumbo; se ve si la hora tiene menos de 800 ms) indexada por numero de actor. Los compañeros van en los
// ultimos lugares (31 - jugador); solo chocarian con un aliado de la IA con indice de actor 28 o mas.
// Un compañero caido se dibuja como una cruz roja (Coop_CompassIcon). UO: por ahora solo los caidos.
const uint32_t COMPASS_FRIENDS_RVA = g::uo ? 0x2767b0 : 0x12601c, CG_TIME_RVA = g::uo ? 0x26d9d4 : 0x11e0a4;
// CG_DrawRotatedPic (x, y, ancho, alto, angulo y el shader: CoD1 en EDX, UO sexto argumento) y su llamada por aliado
const uint32_t ROTATED_PIC_RVA = g::uo ? 0x13c30 : 0x12260, FRIEND_PIC_CALL_RVA = g::uo ? 0xf2b0 : 0xd96c;
const uint32_t CG_SYSCALL_RVA = g::uo ? 0x6e980 : 0x657e8, WHITE_SHADER_RVA = g::uo ? 0x24e4b0 : 0x1016d0;
extern "C" uint8_t* g_rotatedPic;
uint8_t* g_rotatedPic;

// Por cada aliado de la brujula, antes de dibujar la flecha (slot = x de su lugar en la tabla; r = x, y, ancho, alto).
// Devuelve 1 si es un compañero caido: va la cruz y no la flecha.
extern "C" int __cdecl Coop_CompassIcon(const uint8_t* slot, const float* r)
{
    uint8_t* cg = g_rotatedPic - ROTATED_PIC_RVA;
    int p = 31 - (int)(slot - (cg + COMPASS_FRIENDS_RVA)) / 16;
    if (p < 0 || p >= g::MAX_CLIENTS || S->role == NONE || !S->downed[p]) return 0;
    compass::DrawFallen(r, [cg](float x, float y, float w, float h, const float* color) {
        int white = *(int*)(cg + WHITE_SHADER_RVA);
        (*(int(__cdecl**)(int, ...))(cg + CG_SYSCALL_RVA))(0x4a, color);  // trap_R_SetColor
        ((void(__attribute__((regparm(2)))*)(int, int, float, float, float, float, float, int))g_rotatedPic)(0, white, x, y, w, h,
                                                                                                         0, white);
    });
    return 1;
}
asm(R"(
.intel_syntax noprefix
.globl _Coop_CompassIconStub
_Coop_CompassIconStub:
    push edx
    lea eax, [esp+8]
    push eax
    push esi
    call _Coop_CompassIcon
    add esp, 8
    pop edx
    test eax, eax
    jnz 1f
    jmp dword ptr [_g_rotatedPic]
1:  ret
.att_syntax
)");
extern "C" void Coop_CompassIconStub();

void HookCompass(bool on)
{
    uint8_t* cg = (uint8_t*)GetModuleHandleA(g::CgameDll());
    if (!cg) return;
    uint8_t *call = cg + FRIEND_PIC_CALL_RVA, *pic = cg + ROTATED_PIC_RVA;
    uint8_t* to = call[0] == 0xE8 ? call + 5 + *(int32_t*)(call + 1) : nullptr;
    if (on && to == pic) {
        g_rotatedPic = pic;
        hook::PatchRel32((uintptr_t)call, (void*)Coop_CompassIconStub);
        Log("brujula: los caidos van con una cruz");
    }
    if (!on && to == (uint8_t*)Coop_CompassIconStub) hook::PatchRel32((uintptr_t)call, pic);
}

void DrawTeamOnCompass(uint8_t mask, const float (*pos)[3], int self)
{
    uint8_t* cg = (uint8_t*)GetModuleHandleA(g::CgameDll());
    if (!cg) return;
    HookCompass(true);
    int now = *(int*)(cg + CG_TIME_RVA);
    for (int p = 0; p < g::MAX_CLIENTS; ++p) {
        if (p == self || !(mask >> p & 1) || (g::uo && !S->downed[p])) continue;
        int32_t* slot = (int32_t*)(cg + COMPASS_FRIENDS_RVA) + (31 - p) * 4;
        slot[0] = now;
        memcpy(slot + 1, pos[p], 12);
    }
}
uint8_t g_team;                            // remoto: jugadores en el mapa segun el host (mascara)
float g_teamPos[g::MAX_CLIENTS][3];        // x, y, rumbo de cada uno

// diagnostico: cuantas listas de enlaces de caminos (gentity+0x2b6) estan rotas (ver Cmd_CoopLists)
int BrokenPathLists(int* lists)
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game || !g::sv_gentities || g::uo) return 0;  // UO: nodos de caminos sin ubicar
    uint8_t* nodes = *(uint8_t**)(game + 0x2dc1c0);
    int bad = 0, count = 0;
    for (int e = 0; e < g::sv_numEntities; ++e) {
        uint8_t* ent = g::Entity(e);
        uint16_t head = *(uint16_t*)(ent + 0x2b6), cur = head;
        if (!head) continue;
        ++count;
        int steps = 0;
        do {
            uint16_t next = *(uint16_t*)(nodes + cur * 8 + 6);
            if (!next || *(uint16_t*)(nodes + next * 8 + 4) != cur || ++steps > 4096) { ++bad; break; }
            cur = next;
        } while (cur != head);
    }
    if (lists) *lists = count;
    return bad;
}

void CheckPathLists(const char* when)
{
    int lists, bad = BrokenPathLists(&lists);
    Log("listas de caminos %s: %d, rotas %d", when, lists, bad);
}

// Un checkpoint guardado con remotos los carga como jugadores del juego sin cliente del motor (HookLoad): el "jugador
// guardado". El remoto que vuelve a entrar lo retoma (HostJoin: lugar, vida y armas de la partida). Si en
// GHOST_WAIT_MS nadie lo retoma se desconecta (ClientDisconnect, vmMain 4); mientras espera no recibe daño.
constexpr DWORD GHOST_WAIT_MS = 60000;
DWORD g_ghostSince[g::MAX_CLIENTS];

bool IsGhost(int n)
{
    if (!g::svs_clients || !g::sv_gameClients) return false;
    return !S->remote[n].active && !*(int*)(g::Client(n) + g::CL_STATE) && *(int*)(g::PlayerState(n) + g::GC_CONNECTED);
}

// wait = 0 sin coop (partida cargada jugando solo): nadie puede volver a entrar
void HostDropGhosts(DWORD wait = GHOST_WAIT_MS)
{
    uint8_t* reloading = g::Cvar_FindVar("g_reloading");
    if (g::sv_state != 2 || !g::svs_clients || !g::sv_gameClients || (reloading && *(int*)(reloading + 0x20))) return;
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        if (!IsGhost(n)) {
            g_ghostSince[n] = 0;
            continue;
        }
        DWORD now = GetTickCount();
        if (!g_ghostSince[n]) g_ghostSince[n] = now ? now : 1;  // sin "| 1": quedaba 1 ms adelante y la resta daba enorme
        if (now - g_ghostSince[n] < wait) continue;
        Log("nadie retomo al jugador %d de la partida cargada en %lu s, se desconecta", n, wait / 1000);
        g_ghostSince[n] = 0;
        g::GameCall(4, n);
    }
}

void PlaceJoined(int n);

void HostJoin(const sockaddr_in& from, Reader r)
{
    int qport = r.Get<int>(), lastIncoming = r.Get<int>(), serverCmdSeq = r.Get<int>(), relSeq = r.Get<int>();
    if (!r.Ok()) return;
    const char* name = JoinName(r);
    if (g::sv_state != 2) return HostLobbyJoin(from, name);  // sin partida: queda en el lobby hasta que haya
    if (!g_lobby.Touch(from, name, GetTickCount()))
        Log("lobby: lista llena, %s:%d no se muestra", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
    uint8_t* reloading = g::Cvar_FindVar("g_reloading");
    if (reloading && *(int*)(reloading + 0x20)) return;  // mision fallida: esperar a que cargue el checkpoint
    HostDropGhosts();
    const char* hostMap = g::CvarString("mapname");
    const char* theirMap = r.p < r.end && memchr(r.p, 0, r.end - r.p) ? (const char*)r.p : nullptr;
    if (theirMap && _stricmp(theirMap, hostMap) != 0) {  // que cargue el mapa del host y vuelva (sin ocupar slot)
        Writer w(M_MAP);
        w.Put(hostMap, (int)strlen(hostMap) + 1);
        SendTo(from, w.buf, w.len);
        return;
    }
    int n = FindSlot(from);
    if (n < 0) {
        for (int i = 1; i < g::MAX_CLIENTS && n < 0; ++i)  // primero un jugador guardado que nadie retomo
            if (IsGhost(i)) n = i;
        for (int i = 1; i < g::MAX_CLIENTS && n < 0; ++i)
            if (*(int*)(g::Client(i) + g::CL_STATE) == 0) n = i;
        if (n < 0) {
            Writer w(M_FULL);
            SendTo(from, w.buf, w.len);
            return;
        }
        bool ghost = IsGhost(n);
        Remote* rm = &S->remote[n];
        memset(rm, 0, sizeof *rm);
        memset(rm->dobjSig, 0xff, sizeof rm->dobjSig);  // la primera vez se manda todo, incluso "sin DObj"
        rm->active = true;
        rm->addr = from;

        // como SVC_DirectConnect (0x448d70) pero en el slot n y continuando los contadores del que entra
        uint8_t* cl = g::Client(n);
        memset(cl, 0, g::CLIENT_SIZE);
        uint8_t* nc = cl + g::CL_NETCHAN;
        *(int*)(nc + g::NC_SOCK) = NS_SERVER;
        *(netadr_t*)(nc + g::NC_ADR) = ToNet(from);
        *(int*)(nc + g::NC_QPORT) = qport & 0xffff;
        *(int*)(nc + g::NC_IN) = 0;
        *(int*)(nc + g::NC_OUT) = lastIncoming + 10;  // el cgame del que entra ya vio snapshots hasta ahi
        if (g::uo) {
            g::SV_AllocClientBuffers(cl);
        } else {
            *(int*)(cl + 4) = 0x18000;
            *(void**)(cl + 8) = g::Z_Malloc(0x18000);
            *(void**)(cl + 0x10) = g::Z_Malloc(0x400);
            *(void**)(cl + 0xc) = g::Z_Malloc(0x400);
            *(void**)(cl + 0x14) = *(void**)(cl + 8);
        }
        *(int*)(cl + g::CL_RELSEQ) = *(int*)(cl + g::CL_RELACK) = *(int*)(cl + g::CL_RELSENT) = serverCmdSeq;
        *(int*)(cl + g::CL_LASTCLIENTCMD) = relSeq;
        *(int*)(cl + g::CL_GAMESTATEMSG) = *(int*)(nc + g::NC_OUT);
        *(int*)(cl + g::CL_STATE) = 1;

        // El jugador guardado de la partida cargada ya esta en el juego (con su lugar, vida y armas): solo le faltaba el
        // cliente del motor. ClientConnect/ClientBegin lo volverian a poner nuevo en el inicio del mapa.
        if (ghost) {
            g_ghostSince[n] = 0;
            *(uint8_t**)(cl + g::CL_GENTITY) = g::Entity(n);
            *(int*)(cl + g::CL_DELTA) = -1;
            FixClientNum(n);
            const float* o = (const float*)(g::PlayerState(n) + 0x14);
            Log("host: jugador remoto %s:%d retoma al jugador %d de la partida cargada (%.0f %.0f %.0f, vida %d)",
                inet_ntoa(from.sin_addr), ntohs(from.sin_port), n, o[0], o[1], o[2], *(int*)(g::Entity(n) + g::GE_HEALTH));
            g::Com_Printf("^2COOP: a player rejoined (slot %d)\n", n);
        } else {
            // como SV_ClientEnterWorld (0x448e40), que tiene el ClientConnect fijo en 0
            // ClientConnect (gamex86 RVA 0x14800) empieza reiniciando el sistema de caminos de la IA (call 0x6fde0 en
            // RVA 0x14808): en el SP pasa una vez al cargar el mapa. Mas tarde deja a las puertas que bloquean caminos
            // apuntando a nodos liberados, y la carga de partida se cuelga en G_FreeEntity. Para los remotos se saltea.
            uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
            uint8_t* call = game ? game + g::G_CONNECT_PATHINIT : nullptr;
            uint8_t saved[5] = {};
            bool skip = call && call[0] == 0xE8 && call + 5 + *(int32_t*)(call + 1) == game + g::G_PATHINIT;
            if (skip) {
                memcpy(saved, call, 5);
                hook::Write((uintptr_t)call, "\x0F\x1F\x44\x00\x00", 5);  // nop de 5 bytes
            } else {
                Log("ClientConnect: no se encontro la llamada a la init de caminos; se llama completo");
            }
            g::GameCall(2, n);
            if (skip) hook::Write((uintptr_t)call, saved, 5);
            CheckPathLists("despues de ClientConnect");
            *(uint8_t**)(cl + g::CL_GENTITY) = g::Entity(n);
            *(int*)(cl + g::CL_DELTA) = -1;
            g::GameCall(3, n);
            FixClientNum(n);
            Log("host: jugador remoto %s:%d -> slot %d (qport %d)", inet_ntoa(from.sin_addr), ntohs(from.sin_port), n, qport);
            PlaceJoined(n);
            g::Com_Printf("^2COOP: a player joined (slot %d)\n", n);
        }
    }
    Writer w(M_ACCEPT);
    w.Put<int>(n);
    const char* map = g::CvarString("mapname");
    w.Put(map, (int)strlen(map) + 1);
    SendTo(from, w.buf, w.len);
    SendGamestate(n);
}

// estados de entidad que el SP no manda en el snapshot (el cgame los lee de la memoria del servidor)
void SendEntities(int n)
{
    Remote* rm = &S->remote[n];
    DWORD now = GetTickCount();
    Writer w(M_ENTS);
    int countPos = w.len;
    uint16_t count = 0;
    w.Put<uint16_t>(0);
    auto flush = [&] {
        if (!count) return;
        memcpy(w.buf + countPos, &count, 2);
        SendTo(rm->addr, w.buf, w.len);
        w = Writer(M_ENTS);
        countPos = w.len;
        count = 0;
        w.Put<uint16_t>(0);
    };
    for (int i = 0; i < g::snap_numEntities; ++i) {
        int e = g::snap_entities[i];
        if (e < 0 || e >= g::MAX_GENTITIES) continue;
        const uint8_t* st = g::Entity(e);
        // shortcut: sin acks; lo cambiado va siempre y todo se reenvia cada 1 s por si se perdio un paquete
        if (!memcmp(rm->lastEnt[e], st, g::ENTSTATE_SIZE) && now - rm->lastSent[e] < 1000) continue;
        memcpy(rm->lastEnt[e], st, g::ENTSTATE_SIZE);
        rm->lastSent[e] = now;
        if (w.len + 2 + g::ENTSTATE_SIZE > MAX_PACKET) flush();
        w.Put<uint16_t>((uint16_t)e);
        w.Put(st, g::ENTSTATE_SIZE);
        ++count;
        ++g_statEnts;
    }
    flush();
}

// ---------- DObj y animaciones (el SP los comparte por memoria entre servidor y cliente) ----------

uint32_t DObjSig(const uint8_t* d)
{
    uint32_t h = 2166136261u;
    auto mix = [&](const void* p, int len) {
        for (int i = 0; i < len; ++i) h = (h ^ ((const uint8_t*)p)[i]) * 16777619u;
    };
    uint8_t* tree = *(uint8_t**)d;
    void* xanim = tree ? *(void**)tree : nullptr;
    mix(d + 0x12, 2);
    mix(d + 0x16, 1);
    mix(d + g::DO_MODELS, 0x20);
    mix(d + g::DO_FLAGS, 0x10);
    mix(d + g::DO_PARENTS, 8);
    mix(&xanim, 4);
    return h ? h : 1;
}

void PutStr(Writer& w, const char* s)
{
    int l = (int)strlen(s);
    if (l > 200) l = 200;
    w.Put<uint8_t>((uint8_t)l);
    w.Put(s, l);
}

bool GetStr(Reader& r, char* out, int size)
{
    int l = r.Get<uint8_t>();
    if (r.p + l > r.end || l >= size) return false;
    memcpy(out, r.p, l);
    out[l] = 0;
    r.p += l;
    return true;
}

// host: forma del DObj (cuando cambia o cada 2 s) y estado de animacion (cada snapshot) de lo visible.
// Se llama justo despues de SV_SendClientSnapshot, que ya copio el estado servidor -> cliente (0x44d8e0).
void SendDObjs(int n)
{
    Remote* rm = &S->remote[n];
    DWORD now = GetTickCount();
    Writer aw(M_ANIM);
    for (int i = 0; i < g::snap_numEntities; ++i) {
        int e = g::snap_entities[i];
        if (e < 0 || e >= g::MAX_GENTITIES) continue;
        uint8_t* d = g::ServerDObj(e);
        uint32_t sig = d ? DObjSig(d) : 0;
        if (sig != rm->dobjSig[e] || (sig && now - rm->dobjSent[e] > 2000)) {
            Writer w(M_DOBJ);
            int nm = d ? d[0x16] : 0;
            if (nm > 8) nm = 8;
            w.Put<uint16_t>((uint16_t)e);
            w.Put<uint8_t>((uint8_t)nm);
            w.Put<uint16_t>(d ? *(uint16_t*)(d + 0x12) : 0);
            uint8_t* tree = d ? *(uint8_t**)d : nullptr;
            PutStr(w, tree ? SafeStr(**(char***)tree) : "");
            for (int k = 0; k < nm; ++k) {
                uint8_t* model = *(uint8_t**)(d + g::DO_MODELS + k * 4);
                PutStr(w, model ? SafeStr(*(char**)model) : "");
                w.Put<uint8_t>(d[g::DO_PARENTS + k]);
                w.Put<uint16_t>(*(uint16_t*)(d + g::DO_FLAGS + k * 2));
            }
            SendTo(rm->addr, w.buf, w.len);
            rm->dobjSig[e] = sig;
            rm->dobjSent[e] = now;
        }
        uint8_t* tree = d ? *(uint8_t**)d : nullptr;
        if (!tree) continue;
        int size = *(int*)(*(uint8_t**)tree + 4);
        int count = 0;
        for (int a = 0; a < size; ++a)
            if (*(uint16_t*)(tree + g::TREE_INFO + a * 2)) ++count;
        if (aw.len + 4 + count * (2 + ANIM_STATE) > MAX_PACKET) {
            SendTo(rm->addr, aw.buf, aw.len);
            aw = Writer(M_ANIM);
        }
        aw.Put<uint16_t>((uint16_t)e);
        aw.Put<uint16_t>((uint16_t)count);
        for (int a = 0; a < size; ++a) {
            uint16_t idx = *(uint16_t*)(tree + g::TREE_INFO + a * 2);
            if (!idx) continue;
            const uint8_t* info = g::xanimInfo + idx * 0x44;
            aw.Put<uint16_t>((uint16_t)a);
            aw.Put(info + 0x1c, 4);
            aw.Put(info + 0x24, 2);
            aw.Put(info + 0x28, 16);
        }
    }
    if (aw.len > 5) SendTo(rm->addr, aw.buf, aw.len);
}

void FreeTreeInfos(uint8_t* tree)
{
    int size = *(int*)(*(uint8_t**)tree + 4);
    for (int a = 0; a < size; ++a) {
        uint16_t* slot = (uint16_t*)(tree + g::TREE_INFO + a * 2);
        if (*slot) ReleaseInfo(tree, slot);
    }
}

// El arbol se libera al final: DObjFree (0x477020) todavia lo usa, y el cliente suelta su referencia
// al DObj recien en Com_SyncClientDObjs.
uint8_t* FindXAnim(const char* name);
bool XAnimLoaded(const uint8_t* xanim)
{
    for (int i = 0; i < 256; ++i)
        if (g::xanimTable[i] == xanim) return true;
    return false;
}

// Los arboles propios (DObj copiados del host en el que se une, cuerpos en el host) van al heap y no a la memoria de
// los scripts (65536 bloques de 8 bytes): un soldado son 9 KB que el asignador redondea a 16 KB, y en UO bastogne1 el
// que se une se quedaba sin esa memoria al bajarse del jeep y ver mas soldados ("MT_AllocIndex: failed allocation of
// 9206 bytes for script usage"). El juego no los libera ni los guarda: solo los usa por el DObj.
uint8_t* CreateOwnTree(uint8_t* xanim)
{
    uint8_t* tree = (uint8_t*)calloc(1, g::TreeBytes(xanim));
    if (tree) *(uint8_t**)tree = xanim;
    return tree;
}
// Con el XAnim ya descargado (el juego recargo los assets al volver a entrar tras un checkpoint) sus infos ya no
// existen: solo se suelta la memoria.
void FreeOwnTree(uint8_t* tree)
{
    if (XAnimLoaded(*(uint8_t**)tree)) FreeTreeInfos(tree);
    free(tree);
}

// Al recargar el mapa los arboles propios no se liberan con el DObj (el servidor local corre un frame mas y los
// usa): se guardan y se liberan con el mapa nuevo cargado (JoinerHijack). Sus infos se sueltan ya: CoD1 no las limpia
// al cargar (checkpoint o nivel nuevo), y con las del mapa anterior el que se une se cerraba con "exceeded maximum
// number of anim info" al rato de recargar (issue #10).
uint8_t* g_oldTrees[g::MAX_GENTITIES];
int g_oldTreeCount;
void KeepOldTrees()
{
    for (int e = 0; e < g::MAX_GENTITIES; ++e) {
        uint8_t* tree = S->ownTree[e];
        if (!tree || g_oldTreeCount >= g::MAX_GENTITIES) continue;
        if (XAnimLoaded(*(uint8_t**)tree)) FreeTreeInfos(tree);
        g_oldTrees[g_oldTreeCount++] = tree;
    }
}
void FreeOldTrees()
{
    if (g_oldTreeCount) Log("joiner: libero %d arboles del mapa anterior", g_oldTreeCount);
    for (int i = 0; i < g_oldTreeCount; ++i) free(g_oldTrees[i]);
    g_oldTreeCount = 0;
}

// Al unirse: los soldados que el nivel local alcanzo a crear antes de congelarse tienen sus infos de animacion en el
// pool del juego (~2048), y esas infos no se soltaban hasta cambiar de mapa. Con las del host encima, en niveles con
// muchos soldados (redsquare) el que se une se cerraba con "exceeded maximum number of anim info" (issue #10). El
// juego local ya no anima a nadie: se sueltan (el arbol queda sin infos, como recien creado).
void FreeLocalAnimInfos()
{
    auto inUse = [] { return g::uo ? -1 : *(int*)g::xanimInfo; };  // CoD1: infos en uso en 0xa6d000 (ver 0x47d2fd)
    int trees = 0, before = inUse();
    for (int e = 0; e < g::MAX_GENTITIES; ++e) {
        uint8_t* d = g::serverObjMap[e] ? g::ServerDObj(e) : nullptr;
        uint8_t* tree = d ? *(uint8_t**)d : nullptr;
        if (!tree || tree == S->ownTree[e] || !XAnimLoaded(*(uint8_t**)tree)) continue;
        FreeTreeInfos(tree);
        ++trees;
    }
    Log("joiner: infos de animacion del nivel local soltadas (%d arboles, %d -> %d en uso)", trees, before, inUse());
}

// Al unirse, los DObj del nivel local (cargado de cero) quedaban puestos hasta que llegaba el del host para cada
// entidad, y el primer frame dibujaba entidades del host con el DObj local del mismo numero. Si no eran lo mismo (el
// host ya avanzo en el nivel, u otra instalacion con otra lista de modelos), el modelo del DObj y el de dibujo
// (DObj+0x38, indice de modelo que ya es el de la lista del host) no coincidian y el que se une se cerraba en
// CoDSP.exe+106b42 (nivel de detalle que el modelo de dibujo no tiene). Se sueltan todos: el host manda los suyos
// enseguida (la primera vez manda todo, tambien "sin DObj", y eso ya soltaba los locales).
void FreeLocalDObjs()
{
    int n = 0;
    for (int e = 0; e < g::MAX_GENTITIES; ++e)
        if (g::serverObjMap[e] && !S->ownTree[e]) {
            g::Com_ServerDObjFree(e);
            ++n;
        }
    if (n) g::Com_SyncClientDObjs();
    Log("joiner: %d DObj del nivel local soltados (el host manda los suyos)", n);
}

void JoinerFreeDObj(int e)
{
    uint8_t* tree = S->ownTree[e];
    S->ownTree[e] = nullptr;
    if (g::serverObjMap[e]) g::Com_ServerDObjFree(e);
    g::Com_SyncClientDObjs();
    if (tree) FreeOwnTree(tree);
}

uint8_t* FindXAnim(const char* name)
{
    for (int i = 0; i < 256; ++i) {
        uint8_t* x = g::xanimTable[i];
        if (x && !_stricmp(SafeStr(*(char**)x), name)) return x;
    }
    return nullptr;
}

// r_errorOnConflicts: con el nivel ya cargado, un modelo nuevo es el error "model '%s' not precached". El que se une
// recibe modelos que su nivel local no cargo (configstrings, armas y cuerpos del host: weapon_luger y
// gear_US_carbinebelt al pasar de burnville a dawnville, el host trae armas del nivel anterior); mientras esta unido
// el renderer los carga igual.
void AllowLateModels(bool on)
{
    static int saved = -1;
    int* strict = g::r_errorOnConflicts ? (int*)(g::r_errorOnConflicts + 0x20) : nullptr;
    if (!strict) return;
    if (on) {
        if (saved < 0) saved = *strict;
        *strict = 0;
    } else if (saved >= 0) {
        *strict = saved;
        saved = -1;
    }
}

void JoinerApplyDObj(Reader r)
{
    ModelEntry models[8] = {};
    uint8_t parents[8];
    char name[256], animName[256];
    int e = r.Get<uint16_t>(), nm = r.Get<uint8_t>(), u12 = r.Get<uint16_t>();
    if (e >= g::MAX_GENTITIES || nm > 8 || !GetStr(r, animName, sizeof animName)) return;
    for (int k = 0; k < nm; ++k) {
        if (!GetStr(r, name, sizeof name)) return;
        parents[k] = r.Get<uint8_t>();
        models[k].flags = r.Get<uint16_t>();
        models[k].model = g::XModelPrecache(name);  // si no estaba cargado lo carga (ver AllowLateModels)
        if (!models[k].model || _stricmp(SafeStr(*(char**)models[k].model), name) != 0) {
            Log("dobj %d: modelo '%s' no resuelto", e, name);
            return;
        }
    }
    if (!r.Ok()) return;
    if (!nm) {
        JoinerFreeDObj(e);
        return;
    }
    uint8_t* xanim = animName[0] ? FindXAnim(animName) : nullptr;
    if (animName[0] && !xanim) {  // assets recargandose (al volver a entrar): el host lo reenvia en 1 s
        Log("dobj %d: no hay arbol de animacion '%s' aca", e, animName);
        return;
    }
    uint8_t* d = g::ServerDObj(e);
    bool same = d && d[0x16] == nm && (*(uint8_t**)d ? **(uint8_t***)d : nullptr) == xanim;
    for (int k = 0; same && k < nm; ++k) same = *(void**)(d + g::DO_MODELS + k * 4) == models[k].model;
    if (!same) {
        JoinerFreeDObj(e);
        uint8_t* tree = xanim ? CreateOwnTree(xanim) : nullptr;
        S->ownTree[e] = tree;
        DObjCreate(models, nm, tree, e, u12);
        d = g::ServerDObj(e);
        if (!d) return;
    }
    for (int k = 0; k < nm; ++k) {
        d[g::DO_PARENTS + k] = parents[k];
        *(uint16_t*)(d + g::DO_FLAGS + k * 2) = models[k].flags;
    }
}

void JoinerApplyAnims(Reader r)
{
    static uint8_t seen[4096];
    while (r.p + 4 <= r.end) {
        int e = r.Get<uint16_t>(), count = r.Get<uint16_t>();
        if (r.p + count * (2 + ANIM_STATE) > r.end || e >= g::MAX_GENTITIES) return;
        uint8_t* d = g::ServerDObj(e);
        uint8_t* tree = d ? *(uint8_t**)d : nullptr;
        int size = tree ? *(int*)(*(uint8_t**)tree + 4) : 0;
        if (size > (int)sizeof seen) size = 0;
        memset(seen, 0, size);
        for (int k = 0; k < count; ++k) {
            int a = r.Get<uint16_t>();
            const uint8_t* st = r.p;
            r.p += ANIM_STATE;
            if (a >= size) continue;
            seen[a] = 1;
            uint16_t* slot = (uint16_t*)(tree + g::TREE_INFO + a * 2);
            if (!*slot) {  // como XAnimSetGoalWeight (0x47dd90) cuando el nodo no tenia info
                uint8_t* p = g::XAnimAllocInfo(tree, a);
                memset(p + 0xc, 0, 0x38);
                *(uint16_t*)(p + 4) = 0;
                *(uint16_t*)(p + 2) = 0xffff;
                *(uint16_t*)p = 0;
                *(uint16_t*)(p + 6) = 0;
            }
            uint8_t* info = g::xanimInfo + *slot * 0x44;
            memcpy(info + 0x1c, st, 4);
            memcpy(info + 0x24, st + 4, 2);
            memcpy(info + 0x28, st + 6, 16);
        }
        for (int a = 0; a < size; ++a) {
            uint16_t* slot = (uint16_t*)(tree + g::TREE_INFO + a * 2);
            if (*slot && !seen[a]) ReleaseInfo(tree, slot);
        }
    }
}

// ---------- cuerpos de los jugadores (el SP no tiene: el jugador nunca se ve a si mismo) ----------

// host: DObj de soldado aliado para la entidad del jugador n (cuerpo + cabeza + casco, unidos al esqueleto del
// cuerpo, como en character/*.gsc).
// Indice de modelo (configstrings CS_MODELS 31..286, "xmodel/<nombre>") que el cliente usa para encontrar el
// modelo de dibujo de cada parte de un DObj (DObj+0x38 = -indice); 0 si el nivel no lo cargo. Solo sirven los
// que el nivel cargo: a mitad de partida XModelPrecache corta el juego con "model '%s' not precached".
const int CS_MODELS = (int)g::A(31, 32), MAX_MODELS = 256;  // UO: un configstring mas antes de los modelos
int ModelIndex(const char* name)
{
    char full[128];
    snprintf(full, sizeof full, "xmodel/%s", name);
    for (int i = 1; i < MAX_MODELS; ++i)
        if (!_stricmp(g::ConfigString(CS_MODELS + i), full)) return i;
    return 0;
}

// Indice del preferido si el nivel lo cargo; si no, del primer modelo cargado que empiece con alguno de los
// prefijos (lista terminada en nullptr) y no contenga `exclude`. 0 si no hay.
int LoadedModel(const char* preferred, const char* const* prefixes, const char* exclude = nullptr)
{
    if (int i = ModelIndex(preferred)) return i;
    for (; *prefixes; ++prefixes)
        for (int i = 1; i < MAX_MODELS; ++i) {
            const char* s = g::ConfigString(CS_MODELS + i);
            if (_strnicmp(s, "xmodel/", 7) || _strnicmp(s + 7, *prefixes, strlen(*prefixes))) continue;
            if (exclude && strstr(s, exclude)) continue;
            return i;
        }
    return 0;
}
const char* ModelName(int index) { return g::ConfigString(CS_MODELS + index) + 7; }

// Modelo del arma en la mano del jugador n: ps.weapon (+0xa0) -> WeaponDef (tabla en gamex86 RVA 0x125650,
// ver giveweapon RVA 0x15020) -> worldModel (+0x188, "xmodel/..."). "" si no tiene arma.
const char* WeaponModelName(int n)
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    uint8_t** defs = game ? *(uint8_t***)(game + g::G_WEAPONDEFS) : nullptr;
    int weapon = *(int*)(g::PlayerState(n) + g::PS_WEAPON);
    if (!defs || weapon <= 0 || weapon >= g::MAX_WEAPONS || !defs[weapon]) return "";
    const char* name = *(const char**)(defs[weapon] + g::WD_WORLDMODEL);
    if (!name || IsBadReadPtr(name, 8)) return "";
    name = _strnicmp(name, "xmodel/", 7) == 0 ? name + 7 : name;
    return ModelIndex(name) ? name : "";  // sin cargar no se puede poner en el cuerpo
}

int g_bodyAnim[g::MAX_CLIENTS] = {-1, -1, -1, -1};  // animacion puesta (-1 = ninguna; tras recargar se vuelve a poner)
int g_bodyParts[g::MAX_CLIENTS];                     // modelos del cuerpo sin contar el arma

// Partes: las preferidas de cada jugador si el nivel las cargo; si no, las de algun aliado del nivel (asi en las
// misiones britanicas y sovieticas salen soldados de esa campaña). Sin cuerpo ni cabeza cargados no hay cuerpo.
void HostCreateBody(int n)
{
    g_bodyAnim[n] = -1;  // arbol nuevo (puede caer en la misma direccion que el viejo)
    static const char* const kParts[g::MAX_CLIENTS][3] = {
        {"character_airborne", "basehead4_04", "gear_US_helmet"},
        {"character_airborne", "basehead_01", "gear_US_helmet_net"},
        {"character_airborne_101", "basehead2_02", "gear_US_helmet"},
        {"character_airborneslvup", "basehead3_03", "gear_US_helmet_scrim"},
    };
    // UO nombra los modelos de otra forma en algunos niveles (sicily1: c_br_body_* + c_br_head_*, issue #17); sin
    // esos no habia cuerpo y los jugadores no se veian
    static const char* const kBodies[] = {"character_airborne", "character_british", "character_soviet", "c_br_body",
                                          "c_rs_body", nullptr};
    static const char* const kHeads[] = {"basehead", "c_br_head", "c_rs_head", nullptr};
    static const char* const kHelmets[] = {"gear_US_helmet", nullptr};
    int parts[3] = {LoadedModel(kParts[n][0], kBodies), LoadedModel(kParts[n][1], kHeads, "axis"), 0};
    if (!parts[0] || !parts[1]) {
        static DWORD lastWarn;
        if (GetTickCount() - lastWarn > 10000) Log("cuerpo %d: el nivel no cargo modelos de soldado aliado", n);
        lastWarn = GetTickCount();
        return;
    }
    if (!_strnicmp(ModelName(parts[0]), "character_airborne", 18)) parts[2] = LoadedModel(kParts[n][2], kHelmets);
    ModelEntry models[4] = {};
    int count = 0;
    for (int index : parts) {
        if (!index) continue;
        models[count].model = g::XModelPrecache(ModelName(index));
        models[count++].flags = (uint16_t)-index;
    }
    g_bodyParts[n] = count;
    const char* weapon = WeaponModelName(n);
    if (*weapon) {
        models[count].model = g::XModelPrecache(weapon);
        models[count].tag = "tag_weapon_right";
        models[count++].flags = (uint16_t)-ModelIndex(weapon);
    }
    uint8_t* xanim = FindXAnim("generic_human.atr");
    uint8_t* tree = xanim ? CreateOwnTree(xanim) : nullptr;
    DObjCreate(models, count, tree, n, 0);
    S->bodyTree[n] = tree;
    Log("cuerpo %d: creado (%s + %s%s%s, arma '%s')", n, ModelName(parts[0]), ModelName(parts[1]), parts[2] ? " + " : "",
        parts[2] ? ModelName(parts[2]) : "", weapon);
}

// el DObj del cuerpo tiene el arma que el jugador lleva en la mano?
bool BodyWeaponMatches(int n)
{
    uint8_t* d = g::ServerDObj(n);
    const char* want = WeaponModelName(n);
    if (!d) return true;
    if (!want[0]) return d[0x16] == g_bodyParts[n];
    uint8_t* model = d[0x16] == g_bodyParts[n] + 1 ? *(uint8_t**)(d + g::DO_MODELS + g_bodyParts[n] * 4) : nullptr;
    return model && !_stricmp(SafeStr(*(char**)model), want);
}

void HostFreeBody(int n)
{
    uint8_t* tree = S->bodyTree[n];
    S->bodyTree[n] = nullptr;
    if (g::serverObjMap[n]) g::Com_ServerDObjFree(n);
    g::Com_SyncClientDObjs();
    if (tree) FreeOwnTree(tree);
    Log("cuerpo %d: borrado", n);
}

bool g_bodyDraw = true;  // prueba: coopbodydraw 0 -> sin cuerpos, los jugadores como en el SP
void Cmd_CoopBodyDraw()
{
    g_bodyDraw = atoi(g::Argv(1)) != 0;
}

// Con algun remoto conectado cada jugador tiene cuerpo; solo, como en el SP.
void HostUpdateBodies()
{
    if (!g::svs_clients) return;
    bool anyRemote = false;
    for (int n = 1; n < g::MAX_CLIENTS; ++n) anyRemote |= S->remote[n].active;
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        bool want = g_bodyDraw && anyRemote && *(int*)(g::Client(n) + g::CL_STATE) == 1;
        bool has = S->bodyTree[n] != nullptr;
        // tambien si el juego borro el DObj, o si cambio el arma (se rearma con la nueva)
        if (has && (!want || !g::serverObjMap[n] || !BodyWeaponMatches(n))) HostFreeBody(n);
        if (want && !S->bodyTree[n] && !g::serverObjMap[n]) HostCreateBody(n);
    }
}

}  // namespace

// cgame (host y remoto): el trap 0xf8 devuelve el entityState de la memoria del servidor. Los jugadores
// (eType 1) no se dibujan; a los demas jugadores con cuerpo se los da como entidad general (eType 0), que
// dibuja su DObj, y sin inclinacion (los angulos son los de la vista).
extern "C" uint8_t* CgEntityState(const int* args)
{
    static uint8_t copy[g::MAX_CLIENTS][g::ENTSTATE_MAX];
    int e = args[1];
    uint8_t* st = g::Entity(e);
    int self = S->role == JOINER ? S->slot : 0;
    // UO: torretas y armas fijas (eType 14 y 15, uo_cgamex86 0x30017700) con eFlags 0x100000 (alguien la usa, lo pone
    // uo_gamex86 0x20041d71) se dibujan encima de todo (renderfx 0x10), como el arma propia en primera persona. En el SP
    // solo las ve asi quien las usa; el host veia a traves de las paredes el ca�on que usaba un remoto (el del tren de
    // kharkov2, issue #20). Si no la usa el host (+0xfc: quien la usa) se la da sin esa marca.
    if (g::uo && S->role == HOST && e >= g::MAX_CLIENTS && e < g::MAX_GENTITIES && (st[0] == 14 || st[0] == 15) &&
        (*(uint32_t*)(st + 0x10) & 0x100000) && *(int*)(st + 0xfc) != 0) {
        static uint8_t gun[g::MAX_GENTITIES][g::ENTSTATE_MAX];
        static int logged = -1;
        memcpy(gun[e], st, g::ENTSTATE_SIZE);
        *(uint32_t*)(gun[e] + 0x10) &= ~0x100000u;
        if (logged != e) logged = e, Log("host: el arma fija %d la usa el jugador %d, se dibuja normal", e, *(int*)(st + 0xfc));
        return gun[e];
    }
    if (!g_bodyDraw || S->role == NONE || e < 0 || e >= g::MAX_CLIENTS || e == self || st[0] != 1 || !g::serverObjMap[e]) return st;
    uint8_t* c = copy[e];
    memcpy(c, st, g::ENTSTATE_SIZE);
    c[0] = 0;
    *(float*)(c + 0x44) = 0;  // apos.trBase: pitch y roll
    *(float*)(c + 0x4c) = 0;
    return c;
}

// XAnim del lado servidor (el lado lo elige inGameCall): las mismas funciones que usa el juego para la IA.
//   BodyAnimKnob: 0x47d8b0 (ECX arbol, EAX anim; goalWeight, blendTime, rate, notify x3) pone la animacion
//                 con su cadena de padres y apaga las hermanas.
//   BodyAnimUpdate: 0x47ccd0 (ECX DObj; dtime, notify) avanza el tiempo.
asm(R"(
.intel_syntax noprefix
.globl _BodyAnimKnob
_BodyAnimKnob:
    mov ecx, [esp+4]
    mov eax, [esp+8]
    push 0
    push 0
    push 0
    push dword ptr [esp+0x20]
    push dword ptr [esp+0x20]
    push dword ptr [esp+0x20]
    call dword ptr [_g_addrAnimKnob]
    add esp, 24
    ret
.globl _BodyAnimUpdate
_BodyAnimUpdate:
    mov ecx, [esp+4]
    push 0
    push dword ptr [esp+0xc]
    call dword ptr [_g_addrAnimUpdate]
    add esp, 8
    ret
.att_syntax
)");
extern "C" void BodyAnimKnob(uint8_t* tree, int anim, float goalWeight, float blendTime, float rate);
extern "C" void BodyAnimUpdate(uint8_t* dobj, float dtime);

asm(R"(
.intel_syntax noprefix
.globl _CgSyscallHook
_CgSyscallHook:
    mov eax, [esp+4]
    mov ecx, [eax]
    cmp ecx, dword ptr [_g_cgEntityTrap]
    jne 1f
    push eax
    call _CgEntityState
    add esp, 4
    ret
1:  jmp dword ptr [_g_addrCgSyscalls]
.att_syntax
)");
extern "C" void CgSyscallHook();

namespace {

// cgvm->systemCall (primer campo del vm_t) se rearma cada vez que el motor recrea el cgame
void HookCgame(bool on)
{
    const uintptr_t CL_CGAME_SYSCALLS = g_addrCgSyscalls;
    void** vm = (void**)g::cgvm;
    if (!vm) return;
    if (on && *vm == (void*)CL_CGAME_SYSCALLS) *vm = (void*)CgSyscallHook;
    if (!on && *vm == (void*)CgSyscallHook) *vm = (void*)CL_CGAME_SYSCALLS;
}

// ---------- animacion de los cuerpos (1.3) ----------

enum BodyAnim { BA_IDLE, BA_WALK, BA_RUN, BA_BACK, BA_LEFT, BA_RIGHT, BA_CROUCH, BA_CROUCHWALK, BA_CROUCHRUN, BA_PRONE,
                BA_CRAWL, BA_DEATH, BA_FIRE, BA_CROUCHFIRE, BA_PRONEFIRE, BA_DOWNED, BA_COUNT };
const char* const kBodyAnimName[BA_COUNT] = {
    "stand_aim_straight", "stand_walk_combat_loop_01", "combatrun_forward_1", "combatrun_back",
    "combatrun_left",     "combatrun_right",           "crouch_aim_straight", "crouchwalk_loop",
    "crouchrun_loop_forward_1", "prone_aim_idle",      "prone_crawl",         "death_stand_dropinplace",
    "stand_shoot_straight", "crouch_shoot_straight",   "prone_shoot_straight",  "wounded_crawlidle",
};
constexpr int EF_FIRING = 0x400;  // eFlags mientras dispara (visto: 0x18 -> 0x418)

int AnimIndex(uint8_t* xanim, const char* name)
{
    int size = *(int*)(xanim + 4);
    for (int i = 0; i < size; ++i) {
        uint8_t* node = xanim + 8 + i * 8;
        uint8_t* parts = *(uint16_t*)node ? nullptr : *(uint8_t**)(node + 4);
        if (parts && !_stricmp(SafeStr(*(char**)parts), name)) return i;
    }
    return -1;
}

// Postura (ps.pm_flags: 1 cuerpo a tierra, 2 agachado), vida y velocidad del jugador -> animacion
int ChooseBodyAnim(int n)
{
    uint8_t* ps = g::PlayerState(n);
    const float* v = (const float*)(ps + 0x20);
    float speed = sqrtf(v[0] * v[0] + v[1] * v[1]);
    int flags = *(int*)(ps + 0xc);
    bool firing = *(int*)(g::Entity(n) + 0x10) & EF_FIRING;
    if (S->downed[n]) return BA_DOWNED;
    if (*(int*)(ps + g::PS_HEALTH) <= 0) return BA_DEATH;
    if (flags & 1) return speed > 5 ? BA_CRAWL : firing ? BA_PRONEFIRE : BA_PRONE;
    if (flags & 2) return speed >= 5 ? (speed < 100 ? BA_CROUCHWALK : BA_CROUCHRUN) : firing ? BA_CROUCHFIRE : BA_CROUCH;
    if (speed < 5) return firing ? BA_FIRE : BA_IDLE;
    float yaw = *(const float*)(g::Entity(n) + 0x48);  // apos.trBase[YAW]
    float rel = atan2f(v[1], v[0]) * 180.0f / 3.14159265f - yaw;
    rel -= 360.0f * floorf((rel + 180.0f) / 360.0f);  // a [-180, 180)
    if (fabsf(rel) <= 50) return speed < 120 ? BA_WALK : BA_RUN;
    if (fabsf(rel) >= 130) return BA_BACK;
    return rel > 0 ? BA_LEFT : BA_RIGHT;
}

// hubo un tiro desde la ultima vez? Cada tiro baja un cargador (ps.ammoclip[64] en +0x1f4, indexado por
// cargador, no por arma): se mira la suma.
bool NewShot(int n)
{
    static int lastClip[g::MAX_CLIENTS];
    const int* clips = (const int*)(g::PlayerState(n) + g::PS_CLIP);
    int clip = 0;
    for (int i = 0; i < g::MAX_WEAPONS; ++i) clip += clips[i];
    bool shot = clip < lastClip[n];
    lastClip[n] = clip;
    return shot;
}

void HostAnimateBodies(float dt)
{
    uint8_t* xanim = FindXAnim("generic_human.atr");
    if (!xanim) return;
    int prevSide = g::inGameCall;
    g::inGameCall = 1;  // lado servidor; el cliente lo copia en cada snapshot (0x47b010)
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        uint8_t* d = g::ServerDObj(n);
        uint8_t* tree = S->bodyTree[n];
        if (!tree || !d || *(uint8_t**)d != tree) { g_bodyAnim[n] = -1; continue; }
        int want = ChooseBodyAnim(n);
        int size = *(int*)(xanim + 4);
        if (want != g_bodyAnim[n]) {
            // el knob solo apaga las hermanas de la hoja: se apaga todo y se enciende la cadena nueva
            for (int a = 1; a < size; ++a)
                if (uint16_t idx = *(uint16_t*)(tree + g::TREE_INFO + a * 2)) {
                    uint8_t* info = g::xanimInfo + idx * 0x44;
                    *(float*)(info + 0x44) = *(float*)(info + 0x48) = *(float*)(info + 0x4c) = 0;
                }
            int index = AnimIndex(xanim, kBodyAnimName[want]);
            // shortcut: sin mezcla (blendTime 0); 0x47ccd0 sin notify no lleva el peso hacia la meta
            if (index > 0) BodyAnimKnob(tree, index, 1.0f, 0.0f, 1.0f);
            else Log("cuerpo %d: no esta la animacion %s", n, kBodyAnimName[want]);
            g_bodyAnim[n] = want;
        } else if ((want == BA_FIRE || want == BA_CROUCHFIRE || want == BA_PRONEFIRE) && NewShot(n)) {
            // otro tiro con el boton apretado: la animacion de disparo (sin bucle) vuelve a empezar
            int index = AnimIndex(xanim, kBodyAnimName[want]);
            if (uint16_t idx = index > 0 ? *(uint16_t*)(tree + g::TREE_INFO + index * 2) : 0) {
                uint8_t* info = g::xanimInfo + idx * 0x44;
                *(float*)(info + 0x38) = *(float*)(info + 0x3c) = 0;
                *(uint16_t*)(info + 0x40) = *(uint16_t*)(info + 0x42) = 0;
            }
        }
        BodyAnimUpdate(d, dt);
        // 0x47ba90 deja el tiempo nuevo en +0x38 (ciclo +0x40) calculado desde el confirmado +0x3c (+0x42); el
        // servidor lo confirma despues, pero tambien solo desde la entidad 4
        for (int a = 0; a < size; ++a)
            if (uint16_t idx = *(uint16_t*)(tree + g::TREE_INFO + a * 2)) {
                uint8_t* info = g::xanimInfo + idx * 0x44;
                *(float*)(info + 0x3c) = *(float*)(info + 0x38);
                *(uint16_t*)(info + 0x42) = *(uint16_t*)(info + 0x40);
            }
        g::XAnimCloneServerToClient(tree);  // 0x44d8e0 lo hace por snapshot pero desde la entidad 4
    }
    g::inGameCall = prevSide;
}

// ---------- daño entre jugadores (opcion: set coop_friendlyfire 1 en el host) ----------

// G_Damage (gamex86 RVA 0x18800): (targ, inflictor, attacker, dir, point, damage, dflags, mod, hitLoc).
// gentity +0x104 = gclient (solo jugadores). gamex86 se recarga con el mapa: se vuelve a enganchar.
using GDamage_t = void(__cdecl*)(uint8_t*, uint8_t*, uint8_t*, float*, float*, int, int, int, int);
const uintptr_t G_DAMAGE_RVA = g::G_DAMAGE;
const uint8_t kGDamagePrologue[8] = {0x83, 0xEC, 0x18, 0x55, 0x8B, 0x6C, 0x24, 0x20};
GDamage_t g_origDamage;
uint8_t* g_damageHooked;  // base de gamex86 enganchada

// ---------- caido y revivir (fase 2, decision D1) ----------
// gentity: +0x1d8 health, +0x134 flags (1 godmode, 2 notarget: la IA no lo ve, 0x20 muerto).
// ps: +0xe4 health, +0xec maxhealth.
constexpr int FL_NOTARGET = 0x2;

// El remoto va en un tanque que maneja el host (tankdrivecountry, tankdrivetown, kursk): al host lo cubre el tanque y el
// remoto, enganchado afuera, caia en segundos. No recibe dano y la IA no lo ve, como en el blindado de CoD2 (issue #36).
// Al manejar, el juego pone el numero del vehiculo en viewlocked_entNum del jugador (de pasajero no).
extern uint8_t* g_riding[g::MAX_CLIENTS];
bool HostDrives(int n)
{
    return n && g_riding[n] && *(int*)(g::PlayerState(0) + g::A(0x360, 0x5a4)) == *(uint16_t*)(g_riding[n] + 6);
}

bool CoopActive()
{
    if (S->role != HOST) return false;
    for (int n = 1; n < g::MAX_CLIENTS; ++n)
        if (S->remote[n].active) return true;
    return false;
}

bool PlayerInGame(int n) { return g::svs_clients && *(int*)(g::Client(n) + g::CL_STATE) == 1; }
uint8_t* PlayerState(int n) { return g::PlayerState(n); }

bool AnyOtherStanding(int n)
{
    for (int m = 0; m < g::MAX_CLIENTS; ++m)
        if (m != n && PlayerInGame(m) && !S->downed[m] && *(int*)(g::Entity(m) + g::GE_HEALTH) > 0) return true;
    return false;
}

void SetHealth(int n, int health)
{
    *(int*)(g::Entity(n) + g::GE_HEALTH) = health;
    *(int*)(PlayerState(n) + g::PS_HEALTH) = health;
}

// aviso en la consola (las ultimas lineas se ven arriba de la pantalla). Texto en Latin-1 como la fuente.
void DownedMessage(int n, bool downed, int self)
{
    if (n == self)
        g::Com_Printf(downed ? "^1COOP: you are down. Wait for a teammate to revive you (Use 3 s)\n"
                             : "^2COOP: you were revived\n");
    else
        g::Com_Printf(downed ? "^1COOP: player %d is down: get close and hold Use for 3 s\n"
                             : "^2COOP: player %d is back up\n", n + 1);
}

// Carteles al centro de la pantalla: el host le manda "cp" a cada jugador (dura cg_centertime). Un cartel fijo
// (caido, barra de levantar) se renueva antes de que se borre; uno suelto (aviso) se manda una vez.
struct Banner {
    char text[128];
    DWORD sent;
    bool keep;
} g_banner[g::MAX_CLIENTS];

void SendBanner(int n, const char* text, bool keep)
{
    if (!PlayerInGame(n)) return;
    char cmd[160];
    snprintf(cmd, sizeof cmd, "cp \"%s\"", text);
    g::SV_SendServerCommand(g::Client(n), cmd);
    Banner& b = g_banner[n];
    snprintf(b.text, sizeof b.text, "%s", text);
    b.sent = GetTickCount();
    b.keep = keep;
}

void KeepBanner(int n, const char* text)  // "" borra el fijo anterior (no un aviso suelto)
{
    Banner& b = g_banner[n];
    if (!*text) {
        if (b.keep) SendBanner(n, "", false);
        return;
    }
    if (b.keep && !strcmp(b.text, text) && GetTickCount() - b.sent < 2000) return;
    SendBanner(n, text, true);
}

void AnnounceDowned(int n, bool downed)
{
    char text[128];
    for (int m = 0; m < g::MAX_CLIENTS; ++m) {
        if (m == n) {
            if (!downed) SendBanner(m, "^2You were revived", false);  // caido: el cartel fijo lo pone HostDownedFrame
        } else if (!S->downed[m]) {
            snprintf(text, sizeof text,
                     downed ? "^1Player %d is down^7\\nGet close and hold Use for 3 seconds"
                            : "^2Player %d is back up",
                     n + 1);
            SendBanner(m, text, false);
        }
    }
}

void SetDowned(int n, bool downed)
{
    S->downed[n] = downed;
    S->reviveTime[n] = 0;
    int& flags = *(int*)(g::Entity(n) + g::GE_FLAGS);
    flags = downed ? flags | FL_NOTARGET : flags & ~FL_NOTARGET;
    Log("jugador %d: %s", n, downed ? "caido" : "levantado");
    DownedMessage(n, downed, 0);
}

// Recien levantado: unos segundos sin daño y sin que la IA le apunte, para que pueda cubrirse (bastogne1: con media
// vida en el mismo lugar volvia a caer a los 6 s, una y otra vez)
constexpr DWORD REVIVE_GRACE_MS = 3000;
DWORD g_revivedAt[g::MAX_CLIENTS];
bool InReviveGrace(int n) { return g_revivedAt[n] && GetTickCount() - g_revivedAt[n] < REVIVE_GRACE_MS; }
bool InJoinGrace();

// Aliados de la IA en el registro (issue #12: el script del nivel queda esperando a un soldado que no llega, sin
// error). Actor en ent+0x108, UO +0x10c; el classname del mapa (actor_ally_...) en +0x12e, UO +0x134; targetname
// en +0x182, UO +0x18a.
const char* EntString(uint8_t* ent, int cod1, int uo)
{
    uint16_t h = *(uint16_t*)(ent + (g::uo ? uo : cod1));
    return h ? SafeStr((const char*)(g::sl_pool + h * 8 + 4)) : "";
}
bool AllyActor(uint8_t* ent)
{
    return *(void**)(ent + (g::uo ? 0x10c : 0x108)) && !strncmp(EntString(ent, 0x12e, 0x134), "actor_ally", 10);
}
// Un aliado por linea: numero, targetname (o classname), posicion y vida. Al abrir el menu el host suele estar por
// recargar porque algo no avanza: queda donde estaba cada uno.
void LogAllies(const char* why)
{
    if (!g::sv_gentities) return;
    int count = 0;
    for (int e = g::MAX_CLIENTS; e < g::sv_numEntities; ++e) {
        uint8_t* ent = g::Entity(e);
        int health = *(int*)(ent + g::GE_HEALTH);
        if (!AllyActor(ent) || health <= 0) continue;
        const char* name = EntString(ent, 0x182, 0x18a);
        const float* o = (const float*)(ent + g::GE_ORIGIN);
        Log("  aliado %d '%s' en (%.0f %.0f %.0f), vida %d", e, *name ? name : EntString(ent, 0x12e, 0x134), o[0], o[1], o[2],
            health);
        ++count;
    }
    Log("aliados vivos (%s): %d", why, count);
}

// daño a los jugadores en el registro, una linea por segundo por jugador como mucho: cuanto y de donde
struct DamageLog { DWORD last; int sum, count; } g_damageLog[g::MAX_CLIENTS];
void LogDamage(int n, uint8_t* attacker, int damage, int mod, int left)
{
    DamageLog& d = g_damageLog[n];
    d.sum += damage;
    ++d.count;
    DWORD now = GetTickCount();
    if (now - d.last < 1000) return;
    int a = attacker && g::sv_gentities && g::sv_gentitySize ? (int)(attacker - g::sv_gentities) / g::sv_gentitySize : -1;
    Log("dano al jugador %d: %d en %d golpes (ultimo: atacante %d, medio %d) -> vida %d", n, d.sum, d.count, a, mod, left);
    d = {now, 0, 0};
}

void __cdecl Hook_GDamage(uint8_t* targ, uint8_t* inflictor, uint8_t* attacker, float* dir, float* point, int damage,
                          int dflags, int mod, int hitLoc)
{
    uint8_t* ff = g::Cvar_FindVar("coop_friendlyfire");
    bool friendlyFire = ff && *(int*)(ff + 0x20);
    bool targPlayer = targ && *(void**)(targ + g::GE_CLIENT);
    if (!friendlyFire && targPlayer && attacker && targ != attacker && *(void**)(attacker + g::GE_CLIENT)) {
        Log("dano entre jugadores bloqueado: %d -> %d (%d)", *(uint16_t*)(attacker + 6), *(uint16_t*)(targ + 6), damage);
        return;  // un jugador no lastima a otro (si a si mismo, como en el SP)
    }
    int n = targPlayer ? *(uint16_t*)(targ + 6) : -1;
    if (n > 0 && n < g::MAX_CLIENTS && S->role == HOST && IsGhost(n)) return;  // jugador guardado esperando a su dueño
    if (n < 0 || n >= g::MAX_CLIENTS || !CoopActive()) {
        bool ally = n < 0 && targ && CoopActive() && *(int*)(targ + g::GE_HEALTH) > 0 && AllyActor(targ);
        char name[64];
        float o[3];
        if (ally) {  // antes del golpe: al morir el juego puede soltar la entidad
            const char* tn = EntString(targ, 0x182, 0x18a);
            snprintf(name, sizeof name, "%s", *tn ? tn : EntString(targ, 0x12e, 0x134));
            memcpy(o, targ + g::GE_ORIGIN, sizeof o);
        }
        // bomber: _bf109_gmi.gsc suma el derribo (la medalla del HUD) solo si el avion lo mato level.player (issue #21).
        // El dano de un companero a un Me-109 va a nombre del host. Modelo de la entidad: +0x131 (setmodel, RVA 0x35fc0).
        if (g::uo && targ && attacker && attacker != g::Entity(0) && *(void**)(attacker + g::GE_CLIENT) && CoopActive() &&
            S->role == HOST && !_stricmp(ModelName(targ[0x131]), "v_ge_air_me-109"))
            attacker = g::Entity(0);
        g_origDamage(targ, inflictor, attacker, dir, point, damage, dflags, mod, hitLoc);
        if (ally && *(int*)(targ + g::GE_HEALTH) <= 0) {
            int a = attacker ? (int)(attacker - g::sv_gentities) / g::sv_gentitySize : -1;
            Log("aliado muerto: %d '%s' en (%.0f %.0f %.0f), atacante %d (%s), medio %d",
                (int)(targ - g::sv_gentities) / g::sv_gentitySize, name, o[0], o[1], o[2], a,
                attacker ? EntString(attacker, 0x12e, 0x134) : "", mod);
        }
        return;
    }
    if (S->downed[n] || InReviveGrace(n) || InJoinGrace()) return;  // caido, recien levantado o alguien recien entro
    if (HostDrives(n)) return;
    // El daño final depende de la zona del golpe (G_Damage lo escala): se aplica con la vida inflada para que
    // no muera adentro, se mide cuanto bajo y recien ahi se decide entre herido, caido o muerto.
    constexpr int BOOST = 100000;
    int health = *(int*)(targ + g::GE_HEALTH);
    SetHealth(n, health + BOOST);
    g_origDamage(targ, inflictor, attacker, dir, point, damage, dflags, mod, hitLoc);
    int left = *(int*)(targ + g::GE_HEALTH) - BOOST;
    LogDamage(n, attacker, health - left, mod, left);
    if (left > 0) {
        SetHealth(n, left);
    } else if (AnyOtherStanding(n)) {
        SetHealth(n, 1);
        SetDowned(n, true);
        AnnounceDowned(n, true);
    } else {
        // Nadie mas en pie: muere el host de verdad, que es lo que dispara la mision fallida del SP y la vuelta
        // al ultimo checkpoint para todos. Un remoto no muere nunca (su muerte recarga la mision de otra forma).
        Log("jugador %d: cayo el ultimo en pie -> muere el host", n);
        if (n != 0) {
            SetHealth(n, 1);
            SetDowned(n, true);
        }
        if (S->downed[0]) SetDowned(0, false);
        SetHealth(0, 1);
        g_origDamage(g::Entity(0), inflictor, attacker, dir, point, BOOST, dflags, mod, hitLoc);
    }
}

// prueba: coopkill <n> <daño> [jugador] -> G_Damage del mundo (o de ese jugador) sobre el jugador n
// (con el modulo de juego como VM actual)
void Cmd_CoopKill()
{
    int n = atoi(g::Argv(1)), damage = g::cmd_argc > 2 ? atoi(g::Argv(2)) : 100000;
    if (n < 0 || n >= g::sv_numEntities || (n < g::MAX_CLIENTS && !PlayerInGame(n)) || !g_origDamage) return;
    uint8_t** currentVM = &g::currentVM;
    uint8_t* prevVM = *currentVM;
    int prevIn = g::inGameCall;
    *currentVM = g::gvm;
    g::inGameCall = 1;
    uint8_t* world = n < g::MAX_CLIENTS ? nullptr : g::Entity(g::MAX_GENTITIES - 2);  // entidad: el mundo la ataca
    int mod = 0;
    if (g::cmd_argc > 3 && PlayerInGame(atoi(g::Argv(3)))) world = g::Entity(atoi(g::Argv(3))), mod = 2;  // bala
    if (mod) Log("coopkill %d: vida %d antes, recibe dano %d", n, *(int*)(g::Entity(n) + g::GE_HEALTH), g::Entity(n)[g::uo ? 0x12d : 0x129]);
    Hook_GDamage(g::Entity(n), world, world, nullptr, nullptr, damage, 0, mod, 0);
    *currentVM = prevVM;
    g::inGameCall = prevIn;
    Log("coopkill %d %d -> vida %d", n, damage, *(int*)(g::Entity(n) + g::GE_HEALTH));
}

// Caido: solo puede mirar. Se filtra el usercmd que el juego lee con SV_GetUsercmd (0x449a10, EAX = cliente).
// usercmd: +4 botones (1 disparar, 0x40 usar, 0x4000 cuerpo a tierra, 0x8000 agachado; el byte alto es el
// arma), +0x14 adelante, +0x15 costado, +0x16 arriba (-127 abajo).
}  // namespace
extern "C" void __cdecl FilterUsercmd(int n, uint8_t* cmd)
{
    if (!S || n < 0 || n >= g::MAX_CLIENTS || !S->downed[n]) return;
    uint32_t& buttons = *(uint32_t*)(cmd + 4);
    buttons = (buttons & 0xffff0000) | 0x4000;
    cmd[0x14] = cmd[0x15] = 0;
    cmd[0x16] = 0x81;
}
// CL_GetUserCmd (0x401050): lo que el cgame usa para predecir al jugador local; sin esto el caido se
// veria parado y disparando hasta que llega la correccion del servidor
extern "C" void __cdecl FilterLocalUsercmd(uint8_t* cmd)
{
    if (S && S->role != NONE) FilterUsercmd(S->role == JOINER ? S->slot : 0, cmd);
}
uint8_t* g_useSkipped;  // torreta sin su funcion de usar por un frame (ver UseByUser)
int g_useSkippedFn;

namespace {

// Levantar: un compañero en pie a menos de REVIVE_DIST manteniendo Usar REVIVE_SECONDS.
constexpr float REVIVE_DIST = 80, REVIVE_SECONDS = 3;

// prueba: coopendlevel <mapa> -> como missionSuccess("<mapa>") del script: pantalla de victoria y despues spmap
// (gamex86: +0x2dbd18 mapa siguiente, +0x2dbd08 con pantalla de victoria, +0x2dbd00 pedido de salida)
// prueba: coopuiclick <x> <y> -> lleva el cursor de los menus a (x, y) de 640x480 y hace clic, sin tocar el mouse
// real (UI vmMain 4 = mover el cursor dx dy, 3 = tecla; K_MOUSE1 = 200 segun la tabla de nombres de teclas)
void Cmd_CoopUiClick()
{
    if (!g::uivm) return;
    int moves[][13] = {{4, -2000, -2000}, {4, atoi(g::Argv(1)), atoi(g::Argv(2))}, {3, 200, 1}, {3, 200, 0}};
    for (auto& m : moves) g::CallVM(g::uivm, m);
}

void Cmd_CoopEndLevel()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game || S->role != HOST || g::cmd_argc < 2) return;
    snprintf((char*)game + g::G_EXIT_MAP, 0x400, "%s", g::Argv(1));
    *(int*)(game + g::G_EXIT_VICTORY) = 1;
    *(int*)(game + g::G_EXIT_REQUEST) = 1;
    Log("coopendlevel %s", g::Argv(1));
}

// prueba: coophealth <n> <vida>
void Cmd_CoopHealth()
{
    int n = atoi(g::Argv(1));
    if (n < 0 || n >= g::MAX_CLIENTS || !PlayerInGame(n)) return;
    SetHealth(n, atoi(g::Argv(2)));
    Log("coophealth %d = %d", n, atoi(g::Argv(2)));
}

// "texto\n||||||||||" con la parte hecha en verde
void ProgressBanner(char* out, size_t size, const char* label, float t)
{
    constexpr int W = 20;
    int done = (int)(t / REVIVE_SECONDS * W);
    done = done < 0 ? 0 : done > W ? W : done;
    snprintf(out, size, "%s\\n^2%.*s^7%.*s", label, done, "||||||||||||||||||||", W - done, "||||||||||||||||||||");
}

void HostDownedFrame(float dt)
{
    int reviving[g::MAX_CLIENTS] = {-1, -1, -1, -1};  // a quien esta levantando cada jugador
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (g_revivedAt[n] && !InReviveGrace(n)) {  // termino la gracia: la IA lo vuelve a ver
            g_revivedAt[n] = 0;
            if (!S->downed[n]) *(int*)(g::Entity(n) + g::GE_FLAGS) &= ~FL_NOTARGET;
        }
        if (!S->downed[n]) continue;
        if (!PlayerInGame(n) || !CoopActive()) { SetDowned(n, false); continue; }
        SetHealth(n, 1);
        const float* o = (const float*)(PlayerState(n) + 0x14);
        int reviver = -1;
        for (int m = 0; m < g::MAX_CLIENTS && reviver < 0; ++m) {
            if (m == n || !PlayerInGame(m) || S->downed[m]) continue;
            const float* p = (const float*)(PlayerState(m) + 0x14);
            float dx = p[0] - o[0], dy = p[1] - o[1], dz = p[2] - o[2];
            bool use = *(uint32_t*)(g::Client(m) + 0x30 + 4) & 0x40;
            if (use && dx * dx + dy * dy + dz * dz < REVIVE_DIST * REVIVE_DIST) reviver = m;
        }
        float before = S->reviveTime[n];
        S->reviveTime[n] = reviver >= 0 ? before + dt : 0;
        if (reviver >= 0 && (int)S->reviveTime[n] != (int)before)
            Log("jugador %d: %d levantandolo (%.0f s)", n, reviver, S->reviveTime[n]);
        if (S->reviveTime[n] >= REVIVE_SECONDS) {
            SetDowned(n, false);
            SetHealth(n, *(int*)(PlayerState(n) + g::PS_MAXHEALTH) / 2);
            g_revivedAt[n] = GetTickCount();
            *(int*)(g::Entity(n) + g::GE_FLAGS) |= FL_NOTARGET;  // hasta que termine la gracia
            AnnounceDowned(n, false);
        } else if (reviver >= 0) {
            reviving[reviver] = n;
        }
    }
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        char text[128] = "", label[64];
        if (S->downed[n] && S->reviveTime[n] > 0) {
            ProgressBanner(text, sizeof text, "^2Being revived", S->reviveTime[n]);
        } else if (S->downed[n]) {
            snprintf(text, sizeof text, "^1YOU ARE DOWN^7\\nWait for a teammate to revive you");
        } else if (reviving[n] >= 0) {
            snprintf(label, sizeof label, "Reviving player %d", reviving[n] + 1);
            ProgressBanner(text, sizeof text, label, S->reviveTime[reviving[n]]);
        }
        KeepBanner(n, text);
    }
}

// Vehiculos (D3). El script sube al jugador con playerlinkto(vehiculo, "tag_player", fraccion) (carride,
// truckride) y lo baja con unlink(). gentity +0x294 = enganche {padre, hermano, tag (string SL u16), hueso,
// offset...}, +0x298 = primer hijo; gclient +0x74c8 = fraccion de giro. gamex86: G_EntLinkTo 0x44b90 (ECX ent,
// EAX tag, push padre; 1 si engancho), 0x45280(ent, 0) fija el offset desde la posicion actual, G_EntUnlink
// 0x44d70 (ESI ent). Si el host va enganchado, los remotos van al mismo padre al costado del host (pasajeros:
// miran y disparan); cuando se baja, se sueltan donde estan.
int EntLinkTo(uint8_t* fn, uint8_t* ent, uint8_t* parent, const char* tag)
{
    int r = (int)tag;
    asm volatile("push %2\n\tcall *%3\n\tadd $4, %%esp" : "+a"(r), "+c"(ent) : "r"(parent), "r"(fn) : "edx", "memory");
    return r;
}
bool HasClassname(uint8_t* ent, const char* name)  // classname (u16 del pool de strings) en +0x12e, UO +0x134
{
    uint16_t cls = *(uint16_t*)(ent + (g::uo ? 0x134 : 0x12e));
    return cls && !strcmp(SafeStr((const char*)(g::sl_pool + cls * 8 + 4)), name);
}

void EntUnlink(uint8_t* fn, uint8_t* ent)
{
    asm volatile("call *%1" : "+S"(ent) : "r"(fn) : "eax", "ecx", "edx", "memory");
}

// Alcanzar al host (D2). Un remoto en pie a mas de CATCHUP_DIST del host durante CATCHUP_SECONDS aparece en el
// rastro del host: los ultimos lugares donde piso (en el suelo, ps+0x54 groundEntityNum != 0x7ff), asi que
// se puede estar ahi sin calcular colisiones. Los caidos no se mueven (hay que ir a buscarlos) y los que van en un
// vehiculo siguen al host por HostVehicles.
constexpr float CATCHUP_DIST = 2000, CATCHUP_SECONDS = 10, FOLLOW_DIST = 400;
constexpr int TRAIL = 40;  // ultimos lugares del host, uno cada 32 unidades que se movio
float g_trail[TRAIL][3];
int g_trailCount, g_trailNext;
float g_farTime[g::MAX_CLIENTS];

float Dist2(const float* a, const float* b)
{
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}

void MoveRemote(int n, const float* spot)
{
    memcpy(PlayerState(n) + 0x14, spot, 12);
    memset(PlayerState(n) + 0x20, 0, 12);           // velocidad
    memcpy(g::Entity(n) + g::GE_ORIGIN, spot, 12);  // r.currentOrigin
    g_farTime[n] = 0;
}

// UO: gclient +0x74 & 0x6000 = en una torreta (como lo mira uo_gamex86 0x20019993)
bool OnTurret(int n) { return g::uo && (*(uint32_t*)(g::PlayerState(n) + 0x74) & 0x6000); }

// Dos jugadores marcados en la misma torreta (UO): el fin de frame de cada jugador con la marca (uo_gamex86 0x20014530)
// corre la torreta para su dueno (torreta +0xfc) y el Usar de cualquiera de los dos baja al dueno (0x20023290, que lo
// devuelve a donde subio). En bomber, si el host subia a la torreta de arriba con el remoto en ella, el remoto quedaba
// marcado sin poder usar nada y cada Usar suyo bajaba y movia al host (issue #21). Al que ya no es el dueno se le saca
// la marca como hace 0x20023290 con el dueno, y queda donde subio el dueno (+0x118 datos de la torreta, +0x6c lugar).
void HostTurretUsers()
{
    if (!g::uo) return;
    if (g_useSkipped) {  // ver UseByUser
        if (!*(int*)(g_useSkipped + 0x1c0)) *(int*)(g_useSkipped + 0x1c0) = g_useSkippedFn;
        g_useSkipped = nullptr;
    }
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (!PlayerInGame(n) || !OnTurret(n)) continue;
        uint8_t* ps = g::PlayerState(n);
        int t = *(int*)(ps + 0x5a4);  // viewlocked_entNum
        if (t < g::MAX_CLIENTS || t >= g::sv_numEntities) continue;
        uint8_t* turret = g::Entity(t);
        int owner = *(int*)(turret + 0xfc);
        if (owner == n || owner < 0 || owner >= g::MAX_CLIENTS || !PlayerInGame(owner)) continue;  // sin dueno: TurretDropFix
        *(uint32_t*)(ps + 0x74) &= ~0x6000u;
        *(int*)(ps + 0x5a0) = 0;      // viewlocked
        *(int*)(ps + 0x5a4) = 0x7ff;  // ENTITYNUM_NONE
        g::Entity(n)[0x12e] = 0;      // usando la torreta
        if (const uint8_t* info = *(uint8_t* const*)(turret + 0x118)) {
            memcpy(ps + 0x14, info + 0x6c, 12);
            memset(ps + 0x20, 0, 12);         // velocidad
            *(uint32_t*)(ps + 0x74) ^= 8;     // EF_TELEPORT_BIT, como 0x20015e50
            memcpy(g::Entity(n) + g::GE_ORIGIN, ps + 0x14, 12);
        }
        Log("jugador %d: la torreta %d ahora es del jugador %d, se baja de ella", n, t, owner);
    }
}

void HostCatchUp(float dt)
{
    const float* host = (const float*)(PlayerState(0) + 0x14);
    // en una torreta cuenta como enganchado: el script de bomber sube al host a la de arriba (useby) y el salto hasta
    // ahi mandaba al remoto adentro de la torreta, metido en el modelo del host (issue #21)
    bool hostLinked = *(uint8_t**)(g::Entity(0) + g::GE_LINK) || OnTurret(0);
    const float* last = g_trailCount ? g_trail[(g_trailNext - 1 + TRAIL) % TRAIL] : nullptr;
    // el host aparecio lejos de su rastro (cargo una partida, se bajo de un vehiculo): el rastro viejo mandaba a los
    // remotos a donde estaba antes (tras cargar partida, al inicio de la mision)
    if (last && Dist2(last, host) > CATCHUP_DIST * CATCHUP_DIST) {
        g_trailCount = 0;
        last = nullptr;
    }
    // el script movio al host de golpe (setorigin: dawnville, foy, bastogne2...): los remotos quedaban donde estaban,
    // a veces fuera de la zona jugable (issue #16). Lo siguen en cuanto el host esta parado: en el suelo, o quieto
    // 1 s (congelado por el script)
    static float prevHost[3], jumpTime;
    static bool follow[g::MAX_CLIENTS];
    bool jumped = !hostLinked && Dist2(prevHost, host) > FOLLOW_DIST * FOLLOW_DIST;
    if (jumped) {
        g_trailCount = 0;
        last = nullptr;
        jumpTime = 0;
    }
    jumpTime = Dist2(prevHost, host) > 4 * 4 ? 0 : jumpTime + dt;
    memcpy(prevHost, host, 12);
    bool hostGround = *(int*)(PlayerState(0) + g::PS_GROUNDENT) != 0x7ff;
    if (!hostLinked && hostGround && (!last || Dist2(last, host) > 32 * 32)) {
        memcpy(g_trail[g_trailNext], host, 12);
        g_trailNext = (g_trailNext + 1) % TRAIL;
        g_trailCount += g_trailCount < TRAIL;
    }
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        float* o = (float*)(PlayerState(n) + 0x14);
        bool free = S->remote[n].active && PlayerInGame(n) && !S->downed[n] && !*(uint8_t**)(g::Entity(n) + g::GE_LINK);
        if (jumped) follow[n] = free;  // solo los que ya estaban en juego (no los que retoma un checkpoint)
        if (!free || hostLinked) follow[n] = false;
        // siempre 1 s quieto: en el mismo frame del salto el juego todavia no marco al host en la torreta (bomber: el
        // remoto aparecia igual metido en la torreta de arriba, issue #21)
        if (follow[n] && jumpTime >= 1) {
            follow[n] = false;
            if (Dist2(o, host) > FOLLOW_DIST * FOLLOW_DIST) {
                Log("jugador %d: el host se movio de golpe, aparece en su lugar (%.0f %.0f %.0f)", n, host[0], host[1],
                    host[2]);
                MoveRemote(n, host);
            }
        }
        bool distant = free && !hostLinked && Dist2(o, host) > CATCHUP_DIST * CATCHUP_DIST;
        g_farTime[n] = distant ? g_farTime[n] + dt : 0;
        if (g_farTime[n] < CATCHUP_SECONDS) continue;
        // el punto mas nuevo del rastro que no quede encima del host ni de otro jugador
        const float* spot = nullptr;
        for (int k = 1; k <= g_trailCount && !spot; ++k) {
            const float* p = g_trail[(g_trailNext - k + TRAIL) % TRAIL];
            bool clear = Dist2(p, host) > 48 * 48;
            for (int m = 1; m < g::MAX_CLIENTS && clear; ++m)
                if (m != n && PlayerInGame(m)) clear = Dist2(p, (const float*)(PlayerState(m) + 0x14)) > 40 * 40;
            if (clear) spot = p;
        }
        if (!spot) continue;  // el host no se movio todavia: se reintenta en el proximo frame
        Log("jugador %d: lejos del host %.0f s, aparece en su rastro (%.0f %.0f %.0f)", n, g_farTime[n], spot[0],
            spot[1], spot[2]);
        MoveRemote(n, spot);
        SendBanner(n, "^3You fell behind: moved next to the host", false);
    }
}

// Recien entrado sin jugador guardado que retomar (ClientBegin lo pone en el inicio del mapa): mas adelante en la
// mision esa zona es prohibida y los scripts del nivel le disparan al "player", que para ellos es el host. Lejos del
// host se lo pone en el lugar del host antes del primer frame (los jugadores no chocan entre si), y 3 s sin daño para
// todos por lo que ya disparo ClientBegin.
DWORD g_joinedAt;
bool InJoinGrace() { return g_joinedAt && GetTickCount() - g_joinedAt < 3000; }

void PlaceJoined(int n)
{
    g_joinedAt = GetTickCount();
    if (!g_joinedAt) g_joinedAt = 1;
    const float* host = (const float*)(PlayerState(0) + 0x14);
    if (Dist2((const float*)(PlayerState(n) + 0x14), host) <= CATCHUP_DIST * CATCHUP_DIST) return;
    float spot[3];
    memcpy(spot, host, 12);
    Log("jugador %d: entra en el lugar del host (%.0f %.0f %.0f), no en el inicio del mapa", n, spot[0], spot[1], spot[2]);
    MoveRemote(n, spot);
}

uint8_t* g_linkFailed[g::MAX_CLIENTS];
uint8_t* g_weaponTried[g::MAX_CLIENTS];
uint8_t* g_riding[g::MAX_CLIENTS];  // el vehiculo al que HostVehicles engancho a cada remoto

// Arma fija que se usa como vehiculo: antiaerea de pegasusday (turret_flak88...), flakvierling de airfield
// (artillery_flakvierling). El modelo de la entidad es su indice en ent+0x12d (UO +0x131), como lo pone setmodel
// (gamex86 0x20032cbd / uo_gamex86 0x2003600d). Los vehiculos que llevan pasajeros son "vehicle_...".
bool FixedGun(uint8_t* ent)
{
    int index = ent[g::uo ? 0x131 : 0x12d];
    const char* s = index ? g::ConfigString(CS_MODELS + index) : "";
    if (_strnicmp(s, "xmodel/", 7)) return false;
    return !_strnicmp(s + 7, "turret_", 7) || !_strnicmp(s + 7, "artillery_", 10);
}

void HostVehicles()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game || !CoopActive()) return;
    uint8_t* hostLink = *(uint8_t**)(g::Entity(0) + g::GE_LINK);
    uint8_t* parent = hostLink ? *(uint8_t**)hostLink : nullptr;
    // una torreta no es un vehiculo: el remoto quedaba en la torreta del host y el host trabado (bomber, issue #16)
    if (parent && HasClassname(parent, "misc_turret")) parent = nullptr;
    // tampoco a un arma fija: el remoto quedaba pegado al arma del host sin poder bajarse
    if (parent && FixedGun(parent)) parent = nullptr;
    static uint8_t* lastParent;
    static DWORD parentSince;  // desde cuando el host va en este vehiculo
    if (parent != lastParent) lastParent = parent, parentSince = GetTickCount();
    uint8_t** currentVM = &g::currentVM;  // como un frame del juego (los traps usan la VM actual)
    uint8_t* prevVM = *currentVM;
    int prevIn = g::inGameCall;
    *currentVM = g::gvm;
    g::inGameCall = 1;
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        if (!S->remote[n].active || !PlayerInGame(n)) {
            g_riding[n] = nullptr;
            continue;
        }
        uint8_t* ent = g::Entity(n);
        uint8_t* link = *(uint8_t**)(ent + g::GE_LINK);
        // enganchado por el juego a algo que no es el vehiculo del host ni lo que se le engancho aca: su propia arma
        // fija (el ca�on del tren de kharkov2). Se lo soltaba y se lo ponia junto al host, desde donde veia el arma de
        // lejos y el arma le seguia dibujada encima (issue #20)
        uint8_t* own = link ? *(uint8_t**)link : nullptr;
        if (own && own != parent && own != g_riding[n]) {
            g_riding[n] = nullptr;
            continue;
        }
        // pasajero con las manos vacias (tanques: el host no tiene arma de infanteria): un arma del nivel
        int& held = *(int*)(PlayerState(n) + g::PS_WEAPON);
        // al empezar el nivel el script todavia no le dio armas al host: se espera a que tenga una, o 3 s en el
        // vehiculo (en los tanques el host va sin arma en la mano y el remoto quedaba sin nada, issue #14)
        bool ready = *(int*)(PlayerState(0) + g::PS_WEAPON) != 0 || (parent && GetTickCount() - parentSince > 3000);
        if (parent && ready && (!held || VehicleWeapon(held)) && g_weaponTried[n] != parent) {
            if (held) {  // el cañón copiado del host antes de este arreglo: fuera de la mano y de la lista
                *(uint32_t*)(PlayerState(n) + g::PS_WEAPONS + held / 32 * 4) &= ~(1u << (held % 32));
                held = 0;
            }
            g_weaponTried[n] = parent;
            GiveHostLoadout(n);  // jeep o camion: el host lleva su arma (bastogne1 daba una thompson con el host de garand)
            if (!held) {
                if (int w = PickLoadedWeapon(game)) GiveWeapon(game, n, w);
                else Log("jugador %d: el nivel no tiene armas de infanteria cargadas", n);
            }
        }
        // el script borro aquello a lo que iban enganchados (el planeador de pegasusnight, el script_origin del
        // tanque de noville) y el juego los solto donde estaban: fuera del mapa o dentro del tanque (issue #16)
        bool dropped = !link && g_riding[n] && g_riding[n] != parent;
        if (dropped) g_riding[n] = nullptr;
        if (!dropped && (link ? *(uint8_t**)link : nullptr) == parent) continue;
        if (link) EntUnlink(game + g::G_ENTUNLINK, ent), g_riding[n] = nullptr;
        if (link || dropped) {
            if (!parent) {  // el host se bajo: a su lado (los jugadores no chocan); en su asiento quedaba trabado
                const float* h = (const float*)(PlayerState(0) + 0x14);  // en la colision del vehiculo (bastogne1)
                memcpy(PlayerState(n) + 0x14, h, 12);
                memset(PlayerState(n) + 0x20, 0, 12);  // velocidad
                memcpy(ent + g::GE_ORIGIN, h, 12);
            }
            Log("jugador %d: se baja del vehiculo%s", n, dropped ? " (el juego lo solto)" : "");
        }
        if (!parent || g_linkFailed[n] == parent) continue;
        // al costado del host (derecha, izquierda, atras) y enganchado desde ahi
        static const float kSide[g::MAX_CLIENTS] = {0, 32, -32, 0}, kForward[g::MAX_CLIENTS] = {0, 0, 0, -40};
        const float* h = (const float*)(PlayerState(0) + 0x14);
        float yaw = *(float*)(g::Entity(0) + 0x48) * 3.14159265f / 180;
        float* o = (float*)(PlayerState(n) + 0x14);
        o[0] = h[0] + cosf(yaw) * kForward[n] + sinf(yaw) * kSide[n];
        o[1] = h[1] + sinf(yaw) * kForward[n] - cosf(yaw) * kSide[n];
        o[2] = h[2];
        memset(PlayerState(n) + 0x20, 0, 12);  // velocidad
        memcpy(ent + g::GE_ORIGIN, o, 12);      // r.currentOrigin: de ahi sale el offset
        memcpy(*(uint8_t**)(ent + g::GE_CLIENT) + g::GC_LINKANGLES, *(uint8_t**)(g::Entity(0) + g::GE_CLIENT) + g::GC_LINKANGLES, 12);
        uint16_t tagName = *(uint16_t*)(hostLink + 8);
        const char* tag = tagName ? (const char*)(g::sl_pool + tagName * 8 + 4) : "";
        if (EntLinkTo(game + g::G_ENTLINKTO, ent, parent, tag)) {
            ((void(__cdecl*)(uint8_t*, int))(game + g::G_SETLINKOFFSET))(ent, 0);
            Log("jugador %d: sube al vehiculo del host (entidad %d, tag '%s')", n, *(uint16_t*)(parent + 6), tag);
            g_riding[n] = parent;
        } else {
            g_linkFailed[n] = parent;  // no reintentar con el mismo padre en cada frame
            Log("jugador %d: no se pudo enganchar al vehiculo del host", n);
        }
    }
    *currentVM = prevVM;
    g::inGameCall = prevIn;
}

void HostHideRiders()  // la IA no ve al que va en el tanque del host
{
    static bool was[g::MAX_CLIENTS];
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        bool now = S->remote[n].active && PlayerInGame(n) && HostDrives(n);
        int& flags = *(int*)(g::Entity(n) + g::GE_FLAGS);
        if (now) flags |= FL_NOTARGET;
        else if (was[n] && !S->downed[n] && !InReviveGrace(n)) flags &= ~FL_NOTARGET;
        if (now != was[n]) Log("jugador %d: %s", n, now ? "en el tanque del host, sin dano y la IA no lo ve" : "ya no va en el tanque del host");
        was[n] = now;
    }
}

// ver UseGive: al final del frame el resultado del script pasa al remoto y el host recupera su equipo; un arma que el
// host gana justo despues tambien es del remoto
void RestoreHostSelect(const UseGive& u)
{
    if (CvarInt("cg_weaponSelect") == u.hostSelect) return;
    char v[16];
    snprintf(v, sizeof v, "%d", u.hostSelect);
    g::Cvar_Set("cg_weaponSelect", v);
}

void HostUseGive()
{
    UseGive& u = g_useGive;
    if (u.swapped) {
        // se devuelve cuando el script ya cambio las armas (o a los 200 ms si no hizo nada): el "trigger" lo atiende
        // uno o dos frames del servidor despues, y devolverlo antes hacia que el script de la caja corriera sobre el
        // equipo del host (tiraba una copia de su arma y el remoto no recibia nada, issue #11)
        // Si solo saco armas, se espera a que las devuelva (caja con un Panzerfaust ya en la mano: takeWeapon,
        // "wait 0.1", giveWeapon; con el equipo del host, de dos armas, ese giveWeapon no hacia nada)
        const uint32_t* now = (const uint32_t*)(PlayerState(0) + g::PS_WEAPONS);
        const uint32_t* mine = (const uint32_t*)(u.mine.data + g::PS_WEAPONS - g::PS_AMMO);
        bool same = true, gained = false;
        for (int i = 0; i < g::MAX_WEAPONS / 32; ++i) same &= now[i] == mine[i], gained |= (now[i] & ~mine[i]) != 0;
        int waited = g::sv_time - u.swapTime;
        if ((same && waited < 200) || (!same && !gained && waited < 500)) return;
        u.swapped = false;
        Loadout after;
        ReadLoadout(PlayerState(0), after);
        WriteLoadout(PlayerState(0), u.host);
        RestoreHostSelect(u);
        if (!S->remote[u.n].active || !PlayerInGame(u.n)) {
            u.until = 0;
            return;
        }
        int got = NewWeapon(u.mine, after);
        if (got) after.weapon = got;
        else if (!HasWeapon(after, after.weapon)) after.weapon = u.mine.weapon;
        WriteLoadout(PlayerState(u.n), after);
        if (memcmp(u.mine.data, after.data, LoadoutBytes()) || u.mine.weapon != after.weapon)
            Log("jugador %d: el script le cambio el equipo (arma en la mano %d -> %d), el host sigue con el suyo", u.n,
                u.mine.weapon, after.weapon);
        return;
    }
    if (!u.until) return;
    if ((int)(GetTickCount() - u.until) > 0 || !S->remote[u.n].active || !PlayerInGame(u.n)) {
        u.until = 0;
        return;
    }
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    Loadout now;
    ReadLoadout(PlayerState(0), now);
    int w = NewWeapon(u.host, now);
    if (!w || !game) return;
    WriteLoadout(PlayerState(0), u.host);
    RestoreHostSelect(u);
    uint8_t* prevVM = g::currentVM;
    int prevIn = g::inGameCall;
    g::currentVM = g::gvm;
    g::inGameCall = 1;
    Log("jugador %d: el script le dio al host el arma %d despues de que el remoto usara el disparador: va al remoto", u.n, w);
    GiveWeapon(game, u.n, w);
    g::currentVM = prevVM;
    g::inGameCall = prevIn;
}

// SV_GetUsercmd: llama a la original (EAX = cliente, [esp+4] = destino) y despues a FilterUsercmd(n, cmd)
}  // namespace
extern "C" void* g_getUsercmdTramp;
void* g_getUsercmdTramp;
asm(R"(
.intel_syntax noprefix
.globl _Hook_GetUsercmd
_Hook_GetUsercmd:
    push eax
    push dword ptr [esp+8]
    call dword ptr [_g_getUsercmdTramp]
    add esp, 4
    push dword ptr [esp+8]
    push dword ptr [esp+4]
    call _FilterUsercmd
    add esp, 8
    pop eax
    ret
.globl _Hook_CLGetUserCmd
_Hook_CLGetUserCmd:
    push dword ptr [esp+4]
    call dword ptr [_g_clGetUserCmdTramp]
    add esp, 4
    test eax, eax
    jz 1f
    push eax
    push dword ptr [esp+8]
    call _FilterLocalUsercmd
    add esp, 4
    pop eax
1:  ret
.att_syntax
)");
extern "C" void Hook_GetUsercmd();
extern "C" void Hook_CLGetUserCmd();

// El juego local del que se une no corre (servidor congelado: Hook_SvFrame), pero el cgame le hace usar el tiempo
// libre de CPU por su cuenta (trap 254 -> CoD1 0x44d200, UO 0x44f510 -> vmMain 10 y 11): seguian vivos los scripts
// y vehiculos del mapa local. Tras cargar partida el camion del inicio buscaba sus ruedas en el modelo de otra entidad
// del host y el juego lo echaba ("Script vehicle [convoy_truck_1] needs [tag_wheel_front_left]"). Esas dos llamadas
// no llegan al juego (VM_Call devuelve 0); el resto de la funcion (tiempos) sigue. VM_Call: CoD1 0x44f270, UO
// 0x451570, vm en eax.
//
// Ademas, M_ENTS escribe el estado de las entidades del host sobre las del mapa local, tipo incluido: una entidad local
// quedaba marcada como actor sin serlo y al cerrar el mapa local (G_ShutdownGame, vmMain 1: recarga, desconexion o
// error) el juego buscaba el arbol de ese actor inexistente (-1) y se caia en CoDUOSP.exe+8265b. Los estados locales
// se guardan al conectarse (JoinerHijack) y se reponen antes de cerrar.
extern "C" void* g_vmCallTramp;
void* g_vmCallTramp;
uint8_t g_localStates[g::MAX_GENTITIES][g::ENTSTATE_MAX];
bool g_localStatesSaved;

void SaveLocalStates()
{
    for (int e = 0; e < g::MAX_GENTITIES; ++e) memcpy(g_localStates[e], g::Entity(e), g::ENTSTATE_SIZE);
    g_localStatesSaved = true;
}

extern "C" int __cdecl FrozenVmCall(const uint32_t* sp, uint8_t* vm)
{
    int cmd = (int)sp[1];
    if (cmd == 1 && vm == g::gvm && g_localStatesSaved && g::sv_gentities) {
        for (int e = 0; e < g::MAX_GENTITIES; ++e) memcpy(g::Entity(e), g_localStates[e], g::ENTSTATE_SIZE);
        g_localStatesSaved = false;
        Log("joiner: estados del mapa local repuestos antes de cerrarlo");
        return 0;
    }
    if (!S || !S->frozen || vm != g::gvm || (cmd != 10 && cmd != 11)) return 0;
    static bool logged;
    if (!logged) Log("joiner: el juego local no corre en el tiempo libre (vmMain %d)", cmd);
    logged = true;
    return 1;
}
asm(R"(
.intel_syntax noprefix
.globl _Hook_VmCall
_Hook_VmCall:
    pushad
    push eax
    lea ecx, [esp+36]
    push ecx
    call _FrozenVmCall
    add esp, 8
    test eax, eax
    popad
    jnz 1f
    jmp dword ptr [_g_vmCallTramp]
1:  xor eax, eax
    ret
.att_syntax
)");
extern "C" void Hook_VmCall();

// Cargar partida (Load Game del menu = loadgame, loadgame_continue y Reiniciar nivel = loadgame_restart) no pasa por SV_SpawnServer: el remoto no se
// enteraba y se quedaba donde estaba. Antes de cargar se le dice que mapa cargar. Los comandos y no la funcion que
// los dos llaman (CoD1 0x448520, UO 0x44a700): esa tambien corre cuando entra un jugador y lo mandaba a recargar.
extern "C" void* g_loadTramp[3];
void* g_loadTramp[3];
extern "C" void __cdecl HostBeforeLoad();
asm(R"(
.intel_syntax noprefix
.globl _Hook_LoadGame
_Hook_LoadGame:
    pushad
    call _HostBeforeLoad
    popad
    jmp dword ptr [_g_loadTramp]
.globl _Hook_LoadContinue
_Hook_LoadContinue:
    pushad
    call _HostBeforeLoad
    popad
    jmp dword ptr [_g_loadTramp+4]
.globl _Hook_LoadRestart
_Hook_LoadRestart:
    pushad
    call _HostBeforeLoad
    popad
    jmp dword ptr [_g_loadTramp+8]
.att_syntax
)");
extern "C" void Hook_LoadGame();
extern "C" void Hook_LoadContinue();
extern "C" void Hook_LoadRestart();

// Aviso al actor dueño de un punto de ruta (ver NODE_OWNER_RVA): con ebx = 0 (el dueño es un jugador) no se hace nada
extern "C" void* g_nodeOwnerTramp;
void* g_nodeOwnerTramp;
asm(R"(
.intel_syntax noprefix
.globl _Hook_NodeOwner
_Hook_NodeOwner:
    test ebx, ebx
    jz 1f
    jmp dword ptr [_g_nodeOwnerTramp]
1:  ret
.att_syntax
)");
extern "C" void Hook_NodeOwner();

// G_Trigger (UO RVA 0x47450 / CoD1 0x43810; edi = disparador, esi = quien lo activa): los scripts del nivel esperan
// "trigger" y actuan sobre level.player, que es el host. Con el remoto pisando la zona de muerte del frente de
// bastogne1 (line_zone_field_think) al host le caian los morteros donde estuviera, y los disparadores de avance se
// cumplian sin el host. Como en el SP, los activa solo el host.
extern "C" void* g_triggerTramp;
void* g_triggerTramp;
extern "C" int __cdecl RemoteActivator(uint8_t* ent);
asm(R"(
.intel_syntax noprefix
.globl _Hook_Trigger
_Hook_Trigger:
    push eax
    push ecx
    push edx
    push esi
    call _RemoteActivator
    add esp, 4
    test eax, eax
    pop edx
    pop ecx
    pop eax
    jnz 1f
    jmp dword ptr [_g_triggerTramp]
1:  ret
.att_syntax
)");
extern "C" void Hook_Trigger();

// multi_trigger (CoD1 RVA 0x43980 / UO 0x475c0; esi = disparador, eax = quien lo activa): despues de G_Trigger arma
// la espera del disparador o, si es de un solo uso (trigger_once), lo borra. Con G_Trigger bloqueado para el remoto el
// script no se enteraba pero el disparador se borraba igual: en brecourt "movein" desaparecia con el remoto adelante y
// Moody esperaba para siempre. Para el remoto tampoco corre: el disparador queda como si no lo hubiera pisado.
extern "C" int __cdecl RemotePlayer(uint8_t* ent);
extern "C" void* g_multiTriggerTramp;
void* g_multiTriggerTramp;
asm(R"(
.intel_syntax noprefix
.globl _Hook_MultiTrigger
_Hook_MultiTrigger:
    push eax
    push ecx
    push edx
    push eax
    call _RemotePlayer
    add esp, 4
    test eax, eax
    pop edx
    pop ecx
    pop eax
    jnz 1f
    jmp dword ptr [_g_multiTriggerTramp]
1:  ret
.att_syntax
)");
extern "C" void Hook_MultiTrigger();

// Paso de disparadores de cada jugador en ClientThink (UO RVA 0x136d0 / CoD1 0x11c10; edi = jugador, ecx = origen):
// avisa "touch" y llama al manejador de cada disparador que pisa. Bloquear solo G_Trigger no alcanzo: al host le
// seguian cayendo los morteros de bastogne1 con el remoto en la zona. Para el remoto el paso no corre (solo recorre
// disparadores: armas y botiquines van por otro lado). Los trigger_use tambien se usan en ese paso: para el remoto lo
// hace RemoteTouchPass.
extern "C" void* g_touchPassFn;
void* g_touchPassFn;
extern "C" int __cdecl RemoteTouchPass(uint8_t* ent);
asm(R"(
.intel_syntax noprefix
.globl _Hook_TouchPass
_Hook_TouchPass:
    push eax
    push ecx
    push edx
    push edi
    call _RemoteTouchPass
    add esp, 4
    test eax, eax
    pop edx
    pop ecx
    pop eax
    jnz 1f
    jmp dword ptr [_g_touchPassFn]
1:  ret
.att_syntax
)");
extern "C" void Hook_TouchPass();

// Recoger un arma (Pickup_Weapon, llamada en CoD1 RVA 0x1b046 / UO 0x1d232) termina en una funcion (CoD1 0xb7b0 / UO
// 0xc600, esi = arma) que pone las cvars cg_weaponSelect y cg_weaponSelectTime para que el cliente cambie a esa arma. En
// el SP esas cvars son las del host: si un remoto agarraba un arma que el host tambien tenia, el host la sacaba. Con
// un remoto (edi = quien recoge) la llamada no se hace.
extern "C" void* g_weaponSelectFn;
void* g_weaponSelectFn;
asm(R"(
.intel_syntax noprefix
.globl _Hook_PickupSelect
_Hook_PickupSelect:
    push eax
    push ecx
    push edx
    push edi
    call _RemotePlayer
    add esp, 4
    test eax, eax
    pop edx
    pop ecx
    pop eax
    jnz 1f
    jmp dword ptr [_g_weaponSelectFn]
1:  ret
.att_syntax
)");
extern "C" void Hook_PickupSelect();

extern "C" void __cdecl UseTriggerBy(uint8_t* trigger, uint8_t* player);
extern "C" void* g_clGetUserCmdTramp;
void* g_clGetUserCmdTramp;
namespace {
const uintptr_t SV_GET_USERCMD = g::A(0x449a10, 0x44bbe0);
const uint8_t kGetUsercmdPrologue[6] = {0x56, 0x8B, 0xF0, 0x85, 0xF6, 0x57};

const uintptr_t CL_GET_USERCMD = g::A(0x401050, 0x4011a0);
const uint8_t kCLGetUserCmdPrologueCoD1[8] = {0x56, 0x8B, 0xF0, 0xA1, 0x18, 0xFE, 0x42, 0x01},
              kCLGetUserCmdPrologueUO[8] = {0x56, 0x8B, 0xF0, 0xA1, 0x80, 0x7E, 0x83, 0x04};
const uint8_t* const kCLGetUserCmdPrologue = g::uo ? kCLGetUserCmdPrologueUO : kCLGetUserCmdPrologueCoD1;

// engancha (o restaura) una funcion del exe; el detour vive en esta DLL
void HookExe(bool on, uintptr_t addr, const uint8_t* prologue, int len, void* detour, void*& tramp, const char* name)
{
    bool hooked = *(uint8_t*)addr == 0xE9;
    if (on && !hooked) {
        if (memcmp((void*)addr, prologue, len) != 0) return;
        tramp = hook::Inline(addr, detour, len);
        Log("%s enganchado", name);
    }
    if (!on && hooked && tramp) hook::Write(addr, prologue, len);
}

const uint8_t kVmCallPrologue[8] = {0x8B, 0x4C, 0x24, 0x34, 0x8B, 0x54, 0x24, 0x30};
void HookVmCall(bool on)
{
    HookExe(on, g::A(0x44f270, 0x451570), kVmCallPrologue, 8, (void*)Hook_VmCall, g_vmCallTramp, "VM_Call");
}

void HookUsercmd(bool on)
{
    if (S->role == HOST || !on)
        HookExe(on, SV_GET_USERCMD, kGetUsercmdPrologue, sizeof kGetUsercmdPrologue, (void*)Hook_GetUsercmd,
                g_getUsercmdTramp, "SV_GetUsercmd");
    HookExe(on, CL_GET_USERCMD, kCLGetUserCmdPrologue, 8, (void*)Hook_CLGetUserCmd,
            g_clGetUserCmdTramp, "CL_GetUserCmd");
}

// Checkpoint con remotos: el juego guarda a todos los jugadores conectados y al cargar (solo con el host) cortaba
// con "G_LoadGame: client mis-match in savegame". Se carga igual (el `jne` que saltea el error pasa a `jmp`): los
// remotos guardados quedan en el juego sin cliente del motor y el que vuelve a entrar los retoma (HostJoin). No
// guardarlos rompia otras entidades que los nombran (el camion con el remoto enganchado: cierre al cargar en UO).
// Puntos de ruta de la IA: cuando un jugador pasa a otro punto, el juego avisa al actor dueño de ese punto y de los
// vecinos (UO RVA 0x524d0 / CoD1 0x4dd50, con ebx = actor del dueño: ent+0x10c / +0x108). En el SP el unico jugador
// se saltea a si mismo; en coop el dueño puede ser el otro jugador, que tiene sentient pero no actor, y el juego leia
// el actor vacio (cierre en uo_gamex86.dll+524d0). Sin actor no hay a quien avisar.
const uint32_t NODE_OWNER_RVA = g::uo ? 0x524d0 : 0x4dd50;
const uint8_t kNodeOwnerPrologue[6] = {0x8B, 0x43, 0x04, 0x8B, 0x48, uint8_t(g::uo ? 0x44 : 0x40)};
const uint32_t G_TRIGGER_RVA = g::uo ? 0x47450 : 0x43810;
const uint32_t MULTI_TRIGGER_RVA = g::uo ? 0x475c0 : 0x43980;
const uint8_t kMultiCoD1[7] = {0x51, 0x89, 0x86, 0x04, 0x02, 0x00, 0x00}, kMultiUO[7] = {0x51, 0x89, 0x86, 0x0C, 0x02, 0x00, 0x00};
extern "C" void* g_useByTramp;
extern "C" void* g_attackButtonTramp;
extern "C" void Hook_AttackButton();
extern "C" void Hook_UseBy();
extern "C" void* g_turretOwnerTramp;
extern "C" void Hook_TurretOwner();
// Fin de frame de cada jugador (uo_gamex86 0x20014530): si sigue marcado en una torreta cuyo dueno ya no es un jugador,
// el juego baja "al dueno" (0x20023290) y usa su cliente. En el SP el dueno es siempre ese jugador; en coop la torreta
// de arriba de bomber quedo sin dueno (2047) con el remoto todavia marcado y el host se cerraba con el cliente nulo
// (issue #16). Se pone como dueno al jugador antes, para que lo baje a el.
constexpr uint32_t TURRET_DROP_RVA = 0x1458f;  // UO: push edi; call 0x20023290; add esp, 4 (edi torreta, esi jugador)
const uint8_t kTurretDrop[9] = {0x57, 0xE8, 0xFB, 0xEC, 0x00, 0x00, 0x83, 0xC4, 0x04};
extern "C" void __cdecl TurretDropFix(uint8_t* player, uint8_t* turret)
{
    int owner = *(int*)(turret + 0xfc);
    if (owner >= 0 && owner < g::sv_numEntities && *(void**)(g::Entity(owner) + g::GE_CLIENT)) return;
    int n = (int)(player - g::sv_gentities) / g::sv_gentitySize;
    Log("torreta %d sin dueno (%d) con el jugador %d arriba: se baja el", (int)(turret - g::sv_gentities) / g::sv_gentitySize,
        owner, n);
    *(int*)(turret + 0xfc) = n;
}
extern "C" void* g_turretDropFn;
extern "C" void* g_turretDropRet;
void* g_turretDropFn;
void* g_turretDropRet;
asm(R"(
.intel_syntax noprefix
.globl _Hook_TurretDrop
_Hook_TurretDrop:
    pushad
    push edi
    push esi
    call _TurretDropFix
    add esp, 8
    popad
    push edi
    call dword ptr [_g_turretDropFn]
    add esp, 4
    jmp dword ptr [_g_turretDropRet]
.att_syntax
)");
extern "C" void Hook_TurretDrop();
const uint32_t TURRET_OWNER_RVA = g::uo ? 0x368da : 0x3352a;  // getturretowner: imul eax, eax, <tamano de gentity>
uint8_t g_triggerSaved[8];  // prologo de G_Trigger tal como quedo reubicado en esta carga del modulo
const uint32_t TOUCH_CALL_RVA = g::uo ? 0x14330 : 0x1285c, TOUCH_PASS_RVA = g::uo ? 0x136d0 : 0x11c10;
const uint32_t PICKUP_SELECT_CALL_RVA = g::uo ? 0x1d232 : 0x1b046, WEAPON_SELECT_RVA = g::uo ? 0xc600 : 0xb7b0;

void HookLoad(uint8_t* game, bool on)
{
    uint8_t* jne = game + (g::uo ? 0x30b74 : 0x2de6f);  // jne +0x0d (cliente conectado) antes de "push msg; call"
    if ((jne[0] == 0x75 || jne[0] == 0xEB) && jne[1] == 0x0d && jne[2] == 0x68) {
        const uint8_t op = on ? 0xEB : 0x75;
        if (jne[0] != op) hook::Write((uintptr_t)jne, &op, 1);
        if (on) Log("checkpoint: carga tambien a los remotos guardados");
    }
}

void HookDamage(bool on)
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (on && game && game != g_damageHooked) {
        // UO: scripts como animscripts GetPlayer() hacen getent("player", "classname"); con varios jugadores el
        // juego corta el script con "getent used with more than one entity". Se salta el error y queda el primero
        // (el host): "push msg; call Scr_Error" -> "jmp" al siguiente.
        if (g::uo) {
            uint8_t* err = game + 0x45aef;
            if (err[-2] == 0x74 && err[-1] == 0x0e && err[0] == 0x68 && err[5] == 0xFF && err[6] == 0x15) {
                const uint8_t jmp[2] = {0xEB, 0x0E};
                hook::Write((uintptr_t)err, jmp, 2);
                Log("getent: con varios jugadores devuelve el primero");
            }
        }
        HookLoad(game, true);
        uint8_t* owner = game + NODE_OWNER_RVA;
        if (!memcmp(owner, kNodeOwnerPrologue, 6)) {
            g_nodeOwnerTramp = hook::Inline((uintptr_t)owner, (void*)Hook_NodeOwner, 6);
            Log("puntos de ruta: sin aviso a dueños que no son actores (otro jugador)");
        }
        // "push 1; call [trap]" (el trap es absoluto y se reubica con la DLL) y "add esp, 4; test eax, eax"
        uint8_t* trig = game + G_TRIGGER_RVA;
        if (!memcmp(trig, "\x6A\x01\xFF\x15", 4) && !memcmp(trig + 8, "\x83\xC4\x04\x85\xC0", 5)) {
            memcpy(g_triggerSaved, trig, 8);
            g_triggerTramp = hook::Inline((uintptr_t)trig, (void*)Hook_Trigger, 8);
            Log("disparadores del nivel: los activa solo el host");
        }
        uint8_t* multi = game + MULTI_TRIGGER_RVA;
        if (!memcmp(multi, g::uo ? kMultiUO : kMultiCoD1, 7)) {
            g_multiTriggerTramp = hook::Inline((uintptr_t)multi, (void*)Hook_MultiTrigger, 7);
            Log("disparadores del nivel: el remoto no los gasta");
        }
        // useby: "movzx ecx, word [esi+6]; push 0" con esi = quien usa (ver UseByUser)
        uint8_t* useBy = game + (g::uo ? 0x3591c : 0x325ec);
        if (!memcmp(useBy, "\x0F\xB7\x4E\x06\x6A\x00", 6)) {
            g_useByTramp = hook::Inline((uintptr_t)useBy, (void*)Hook_UseBy, 6);
            Log("useby: el remoto que activo el disparador usa lo que el script le da al host");
        }
        uint8_t* owner2 = game + TURRET_OWNER_RVA;
        const uint8_t kImul[6] = {0x69, 0xC0, uint8_t(g::uo ? 0xD0 : 0xC8), 0x02, 0x00, 0x00};
        if (!memcmp(owner2, kImul, 6)) {
            g_turretOwnerTramp = hook::Inline((uintptr_t)owner2, (void*)Hook_TurretOwner, 6);
            Log("getturretowner: una torreta de un remoto cuenta como del host para los scripts");
        }
        uint8_t* attack = game + 0x17712;  // attackbuttonpressed (UO): mov eax, [esi+0x108] con esi = el jugador
        if (g::uo && !memcmp(attack, "\x8B\x86\x08\x01\x00\x00", 6)) {
            g_attackButtonTramp = hook::Inline((uintptr_t)attack, (void*)Hook_AttackButton, 6);
            Log("attackbuttonpressed: con un remoto en la torreta vale su boton");
        }
        uint8_t* drop = game + TURRET_DROP_RVA;
        if (g::uo && !memcmp(drop, kTurretDrop, 9)) {
            g_turretDropFn = game + 0x23290;
            g_turretDropRet = drop + 9;
            uint8_t jmp[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
            *(int32_t*)(jmp + 1) = (int32_t)((uintptr_t)Hook_TurretDrop - ((uintptr_t)drop + 5));
            hook::Write((uintptr_t)drop, jmp, 9);
            Log("torretas: un jugador en una torreta sin dueno se baja el (no el dueno nulo)");
        }
        uint8_t* call = game + TOUCH_CALL_RVA;
        if (call[0] == 0xE8 && call + 5 + *(int32_t*)(call + 1) == game + TOUCH_PASS_RVA) {
            g_touchPassFn = game + TOUCH_PASS_RVA;
            hook::PatchRel32((uintptr_t)call, (void*)Hook_TouchPass);
            Log("disparadores del nivel: el remoto no los pisa");
        }
        uint8_t* pick = game + PICKUP_SELECT_CALL_RVA;
        if (pick[0] == 0xE8 && pick + 5 + *(int32_t*)(pick + 1) == game + WEAPON_SELECT_RVA) {
            g_weaponSelectFn = game + WEAPON_SELECT_RVA;
            hook::PatchRel32((uintptr_t)pick, (void*)Hook_PickupSelect);
            Log("armas recogidas: las de un remoto no le cambian el arma al host");
        }
        uint8_t* fn = game + G_DAMAGE_RVA;
        if (memcmp(fn, kGDamagePrologue, sizeof kGDamagePrologue) != 0) {
            Log("G_Damage: prologo inesperado, sin opcion de dano entre jugadores");
            g_damageHooked = game;  // no reintentar en cada frame
            return;
        }
        g_origDamage = (GDamage_t)hook::Inline((uintptr_t)fn, (void*)Hook_GDamage, sizeof kGDamagePrologue);
        g_damageHooked = game;
        Log("G_Damage enganchado en %p", fn);
    }
    if (!on && g_damageHooked && g_damageHooked == game && g_origDamage &&
        *(game + G_DAMAGE_RVA) == 0xE9) {  // el detour vive en esta DLL: se restaura antes de descargarla
        hook::Write((uintptr_t)(game + G_DAMAGE_RVA), kGDamagePrologue, sizeof kGDamagePrologue);
        g_damageHooked = nullptr;
    }
    if (!on && game) {
        HookLoad(game, false);
        if (game[NODE_OWNER_RVA] == 0xE9) hook::Write((uintptr_t)(game + NODE_OWNER_RVA), kNodeOwnerPrologue, 6);
        if (game[G_TRIGGER_RVA] == 0xE9 && g_triggerSaved[0]) hook::Write((uintptr_t)(game + G_TRIGGER_RVA), g_triggerSaved, 8);
        if (game[MULTI_TRIGGER_RVA] == 0xE9) hook::Write((uintptr_t)(game + MULTI_TRIGGER_RVA), g::uo ? kMultiUO : kMultiCoD1, 7);
        uint8_t* useBy = game + (g::uo ? 0x3591c : 0x325ec);
        if (useBy[0] == 0xE9) hook::Write((uintptr_t)useBy, "\x0F\xB7\x4E\x06\x6A\x00", 6);
        uint8_t* owner2 = game + TURRET_OWNER_RVA;
        const uint8_t kImul[6] = {0x69, 0xC0, uint8_t(g::uo ? 0xD0 : 0xC8), 0x02, 0x00, 0x00};
        if (owner2[0] == 0xE9) hook::Write((uintptr_t)owner2, kImul, 6);
        if (g::uo && game[TURRET_DROP_RVA] == 0xE9) hook::Write((uintptr_t)(game + TURRET_DROP_RVA), kTurretDrop, 9);
        uint8_t* call = game + TOUCH_CALL_RVA;
        if (call[0] == 0xE8 && call + 5 + *(int32_t*)(call + 1) == (uint8_t*)Hook_TouchPass)
            hook::PatchRel32((uintptr_t)call, game + TOUCH_PASS_RVA);
        uint8_t* pick = game + PICKUP_SELECT_CALL_RVA;
        if (pick[0] == 0xE8 && pick + 5 + *(int32_t*)(pick + 1) == (uint8_t*)Hook_PickupSelect)
            hook::PatchRel32((uintptr_t)pick, game + WEAPON_SELECT_RVA);
    }
}

// Cargar partida desde el menu (tambien tras volver al menu por un error): el juego vuelve a cargar el modulo de
// juego y G_LoadGame corre antes del primer frame del host, donde HookDamage ponia HookLoad ("G_LoadGame: client
// mis-match in savegame"). Windows avisa apenas mapea la DLL, antes de que corra: ahi se aplica. Al descargarla se
// olvida el enganche, para volver a ponerlo aunque la nueva quede en la misma direccion.
struct LdrName { USHORT Length, MaximumLength; const wchar_t* Buffer; };
struct LdrDll { ULONG Flags; const LdrName* FullDllName; const LdrName* BaseDllName; uint8_t* DllBase; ULONG Size; };
void* g_dllCookie;
int g_gameDllLoads;  // cuantas veces se cargo el modulo de juego (el que se une espera una nueva tras pedir devmap)

void CALLBACK OnDllNotification(ULONG reason, const LdrDll* dll, void*)
{
    const wchar_t* want = g::uo ? L"uo_gamex86.dll" : L"gamex86.dll";
    const LdrName* name = dll->BaseDllName;
    if (!name || name->Length != wcslen(want) * 2 || _wcsnicmp(name->Buffer, want, name->Length / 2)) return;
    Log("modulo de juego %s en %p", reason == 1 ? "cargado" : "descargado", dll->DllBase);
    if (reason == 1) ++g_gameDllLoads;
    // tambien sin coop: una partida guardada con remotos tiene que cargar jugando solo (o antes de "Host")
    if (reason == 1) HookLoad(dll->DllBase, true);
    if (reason != 1 && dll->DllBase == g_damageHooked) g_damageHooked = nullptr;
}

void WatchGameDll(bool on)
{
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    if (on && !g_dllCookie) {
        auto reg = (LONG(NTAPI*)(ULONG, void*, void*, void**))GetProcAddress(ntdll, "LdrRegisterDllNotification");
        if (!reg || reg(0, (void*)OnDllNotification, nullptr, &g_dllCookie) != 0) {
            g_dllCookie = nullptr;
            Log("sin aviso de carga del modulo de juego: cargar partida con remotos guardados puede fallar");
        }
    } else if (!on && g_dllCookie) {
        auto unreg = (LONG(NTAPI*)(void*))GetProcAddress(ntdll, "LdrUnregisterDllNotification");
        if (unreg) unreg(g_dllCookie);
        g_dllCookie = nullptr;
    }
}

// Jugadores que se traspasan: en training (y otros mapas) todos aparecen en el mismo lugar y encimados nadie se
// podia mover. ClientThink (gamex86 RVA 0x12600: mov ecx, trace) le da a Pmove el trace del juego (RVA 0x42b00);
// lo cambiamos por este, que deja a los demas jugadores sin contents (gentity+0xc4, ver SV_LinkEntity 0x44db30)
// mientras dura el trace. Las balas y la IA usan otros traces: siguen pegando y chocando con los jugadores.
const uint32_t PMOVE_TRACE_IMM = g::G_PMOVE_TRACE_IMM, GAME_TRACE_RVA = g::G_TRACE;
uint8_t* g_gameBase;
void __cdecl PlayerMoveTrace(void* result, const float* start, const float* mins, const float* maxs, const float* end,
                             int passEnt, int mask)
{
    int saved[g::MAX_CLIENTS];
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        int& contents = *(int*)(g::Entity(n) + g::GE_CONTENTS);
        saved[n] = contents;
        if (n != passEnt) contents = 0;
    }
    ((void(__cdecl*)(void*, const float*, const float*, const float*, const float*, int, int))(g_gameBase + GAME_TRACE_RVA))(
        result, start, mins, maxs, end, passEnt, mask);
    for (int n = 0; n < g::MAX_CLIENTS; ++n) *(int*)(g::Entity(n) + g::GE_CONTENTS) = saved[n];
}

void HookPlayerTrace(bool on)
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game || game[PMOVE_TRACE_IMM - 1] != 0xB9) return;  // mov ecx, imm32
    uintptr_t orig = (uintptr_t)(game + GAME_TRACE_RVA), want = on ? (uintptr_t)PlayerMoveTrace : orig;
    uintptr_t now = *(uintptr_t*)(game + PMOVE_TRACE_IMM);
    if (now == want || (now != orig && now != (uintptr_t)PlayerMoveTrace)) return;  // ya esta, o no es el codigo esperado
    g_gameBase = game;
    hook::Write((uintptr_t)(game + PMOVE_TRACE_IMM), &want, 4);
}

// Prediccion de cada cliente (cgame): choca con las entidades que tengan s.solid (gentity+0x80, lo arma SV_LinkEntity
// en cada link). En 0 para los jugadores despues del frame del servidor: el cgame del host lo lee de la memoria del
// servidor y a los remotos les llega asi en M_ENTS y en sus snapshots.
void PlayersNotSolidForPrediction()
{
    for (int n = 0; n < g::MAX_CLIENTS; ++n)
        if (PlayerInGame(n)) *(int*)(g::Entity(n) + 0x80) = 0;
}

// Pausas (tarea 2.5). El SP se pausa con cl_paused 1: SV_Frame no avanza y el cliente no manda usercmds
// (0x40b3e0). Lo pone la UI al abrir un menu y SV_Frame mismo si la UI esta en pantalla completa (0x44d0a3; el
// JNZ de 0x44d0a6 saltea ese paso).
// "Haz clic para iniciar" (ui/pregame.menu): pausa con el mundo sin dibujar; cg_norender queda en 1 desde la carga
// hasta el clic (uiScript playerstart). El ultimo menu de la UI (uix86+0x1bd394) no sirve: tras un devmap en
// juego queda en 7 aunque la pantalla sea la misma.
bool PregameOpen()
{
    uint8_t* norender = g::Cvar_FindVar("cg_norender");
    return norender && *(int*)(norender + 0x20) && g::cl_paused && *(int*)(g::cl_paused + 0x20);
}

void SkipUiPauseCheck(bool skip)
{
    uint8_t* jnz = (uint8_t*)g::A(0x44d0a6, 0x44f3b6);
    uint8_t want = skip ? 0xEB : 0x75;  // JMP / JNZ original
    if (*jnz != want && (*jnz == 0xEB || *jnz == 0x75)) hook::Write((uintptr_t)jnz, &want, 1);
}

// Fin de nivel en curso (changelevel / missionSuccess / missionFailed): ahi la pausa del SP vale (pantalla de
// victoria). gamex86: +0x2dbd00 pedido de salida, +0x298cac tipo de salida, +0x2dbd18 mapa siguiente.
bool LevelExiting()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    return game && (*(int*)(game + g::G_EXIT_TYPE) || *(int*)(game + g::G_EXIT_REQUEST));
}

// Host: con remotos conectados el menu no pausa (como en multijugador). La pantalla de inicio tras cargar y la de
// fin de nivel si.
bool g_noPause;  // HostNoPause activo: el menu del host no pausa
void HostNoPause()
{
    bool on = g_noPause = CoopActive() && !PregameOpen() && !LevelExiting();
    SkipUiPauseCheck(on);
    if (on && *(int*)(g::cl_paused + 0x20)) {
        g::Cvar_Set("cl_paused", "0");
        Log("host: menu abierto con remotos conectados, el juego sigue");
        LogAllies("menu del host");
    }
}

// El menu principal muestra los botones de partida en curso (Volver a la partida, Guardar...) o los de afuera
// (Continuar partida = cargar lo ultimo guardado) segun cl_paused. Como HostNoPause deja cl_paused en 0, el host
// veia los de afuera. El menu de pakz_coop.pk3 (tools/make_ui.py) mira ui_coop_paused: cl_paused, o 1 si el host
// tiene el menu abierto sin pausa (UI_IS_FULLSCREEN, vmMain 6 de la UI, como 0x4103e0).
void UiPausedFrame()
{
    if (!g::cl_paused) return;
    int args[13] = {6};
    bool paused = *(int*)(g::cl_paused + 0x20) || (g_noPause && g::uivm && g::CallVM(g::uivm, args));
    static int last = -1;
    if (paused == last) return;  // Cvar_Set lo anuncia en la consola
    g::Cvar_Set("ui_coop_paused", paused ? "1" : "0");
    last = paused;
}

// Remoto: "Haz clic para iniciar" se saltea solo, haciendo lo mismo que el clic
void JoinerSkipPregame()
{
    if (!S->joined || !g::uivm || !PregameOpen()) return;
    int args[13] = {7, 0};  // UI_SET_ACTIVE_MENU, ninguno: cierra los menus y suelta el teclado
    g::CallVM(g::uivm, args);
    g::Cvar_Set("cl_paused", "0");
    g::Cvar_Set("cg_norender", "0");
    g::Cbuf_AddText("fade 0 0 0 0 3\n");
    Log("joiner: pantalla de inicio salteada");
}

// Desconexiones (3.3). El host anota cuando llego el ultimo paquete de cada remoto; si pasan REMOTE_TIMEOUT sin
// nada (se cerro el juego, se corto la red) lo suelta: cuerpo, entidad (ClientDisconnect = vmMain 4 del juego;
// el 5 es ClientCommand y el 6 ClientThink) y lugar. Con el menu abierto el remoto no manda usercmds: manda
// M_PING cada segundo. El remoto que no recibe nada del host en HOST_TIMEOUT vuelve al menu principal.
constexpr DWORD REMOTE_TIMEOUT = 8000, HOST_TIMEOUT = 15000;
DWORD g_lastSeen[g::MAX_CLIENTS];  // host: ultimo paquete de cada remoto (0 = sin medir todavia)
DWORD g_hostSeen;                  // remoto: ultimo paquete del host

void HostDropRemote(int n)
{
    Log("host: se libera el lugar del jugador %d (ultimo paquete hace %lu ms)", n, GetTickCount() - g_lastSeen[n]);
    g_lobby.Remove(S->remote[n].addr);
    g_lobbyDirty = true;
    if (S->bodyTree[n]) HostFreeBody(n);
    S->downed[n] = false;
    S->remote[n].active = false;
    g::GameCall(4, n);
    *(int*)(g::Client(n) + g::CL_STATE) = 0;
    g_lastSeen[n] = 0;
    char text[96];
    snprintf(text, sizeof text, "^3Player %d disconnected", n + 1);
    for (int m = 0; m < g::MAX_CLIENTS; ++m)
        if (m != n) SendBanner(m, text, false);
    g::Com_Printf("^3COOP: player %d disconnected\n", n + 1);
    CheckPathLists("despues de ClientDisconnect");
}

// se llama cuando ya no quedan paquetes por leer (asi una traba larga del host no suelta a nadie). Tambien manda
// M_PING cada segundo: en pausa (pantalla de victoria, "Haz clic para iniciar") no salen snapshots.
void HostCheckRemotes()
{
    HostDropGhosts();
    DWORD now = GetTickCount();
    static DWORD lastPing;
    bool ping = now - lastPing > 1000;
    if (ping) lastPing = now;
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        if (!S->remote[n].active || !PlayerInGame(n)) {
            g_lastSeen[n] = 0;
            continue;
        }
        if (ping) {
            Writer w(M_PING);
            SendTo(S->remote[n].addr, w.buf, w.len);
        }
        if (!g_lastSeen[n]) g_lastSeen[n] = now;  // recien entrado o nucleo recargado
        if (now - g_lastSeen[n] > REMOTE_TIMEOUT) {
            HostDropRemote(n);
            continue;
        }
        // Sigue mandando pings pero no confirma comandos (quedo en un menu o en el cartel de un error): al llegar a 256
        // sin confirmar el host cortaba todo con "Server command overflow" (brecourt). Se lo suelta antes.
        int pending = *(int*)(g::Client(n) + g::CL_RELSEQ) - *(int*)(g::Client(n) + g::CL_RELACK);
        if (pending > 200) {
            Log("host: el jugador %d no confirma comandos (%d pendientes)", n, pending);
            HostDropRemote(n);
        }
    }
}

// Antes de que el host cargue un mapa (el checkpoint o uno nuevo) se sueltan los remotos y los cuerpos. Si quedaran
// conectados, la carga les manda comandos que nadie confirma ("Reliable command buffer overflow"); los arboles se
// liberan ahora, mientras su memoria sigue siendo valida. Los remotos cargan `map` y se vuelven a unir solos.
void HostDropRemotes(const char* map, bool freeBodies)
{
    // Los cuerpos se liberan solo antes de un mapa nuevo (Hook_SpawnServer). Con la mision fallida el juego sigue
    // corriendo la pantalla de derrota y le pide al motor el DObj de los jugadores (trap -> 0x449bf0, que se cae si
    // ya no esta); al cargar partida el servidor ya se cerro (svs.clients en 0, esa memoria liberada: 0x45b8f0). En
    // esos casos la carga limpia todo y aca solo se olvidan.
    bool server = g::sv_state == 2 && g::svs_clients;
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (S->bodyTree[n] && server && freeBodies) HostFreeBody(n);
        S->bodyTree[n] = nullptr;
        S->downed[n] = false;
    }
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        if (!S->remote[n].active) continue;
        Writer w(M_RELOAD);
        w.Put(map, (int)strlen(map) + 1);
        for (int k = 0; k < 3; ++k) SendTo(S->remote[n].addr, w.buf, w.len);  // UDP: el remoto atiende el primero
        if (server) *(int*)(g::Client(n) + g::CL_STATE) = 0;
        S->remote[n].active = false;
    }
}

// g_reloading copia el tipo de salida del nivel (gamex86 0x2001e6b0): 1 = mision fallida (pantalla de "La mision
// ha fracasado" hasta que carga el checkpoint), 4 = nivel terminado (pantalla de victoria), 2 = justo antes de
// "spmap <siguiente>", 0x10 = otra salida. Aca solo el 1; el nivel siguiente lo atiende Hook_SpawnServer.
void HostCheckReload()
{
    uint8_t* reloading = g::Cvar_FindVar("g_reloading");
    int value = reloading ? *(int*)(reloading + 0x20) : 0;
    if (value != 1 || !CoopActive()) return;
    // ui_deadquote dice por que fallo (el script la pone antes de missionFailed: salir de la zona, fuego amigo, un
    // personaje muerto; si murio el jugador es una frase al azar)
    Log("host: mision fallida (g_reloading %d, motivo '%s'), se sueltan los remotos hasta que cargue el checkpoint", value,
        SafeStr(g::CvarString("ui_deadquote")));
    HostDropRemotes(g::CvarString("mapname"), false);
}

// SV_SpawnServer(mapa, x) (0x44c1b0; unico llamador SV_Map_f en 0x448246): fin de nivel (spmap), map/devmap en la
// consola. Antes de que arranque el servidor nuevo, los remotos se sueltan y se les dice que mapa cargar.
const uintptr_t SPAWN_SERVER = g::A(0x44c1b0, 0x44e3f0), SPAWN_SERVER_CALL = g::A(0x448246, 0x44a439);

void __cdecl Hook_SpawnServer(const char* map, int x)
{
    if (S && S->role == HOST && CoopActive()) {
        Log("host: carga el mapa %s, los remotos lo cargan y vuelven", map);
        HostDropRemotes(map, true);
    }
    ((void(__cdecl*)(const char*, int))SPAWN_SERVER)(map, x);
}

void HookSpawnServer(bool on)
{
    uint8_t* call = (uint8_t*)SPAWN_SERVER_CALL;
    uintptr_t want = on ? (uintptr_t)Hook_SpawnServer : SPAWN_SERVER;
    if (call[0] == 0xE8 && SPAWN_SERVER_CALL + 5 + *(int32_t*)(call + 1) != want) hook::PatchRel32(SPAWN_SERVER_CALL, (void*)want);
}

const uint8_t kLoadGameCoD1[5] = {0xA1, 0x40, 0xE9, 0x52, 0x01}, kLoadGameUO[5] = {0xA1, 0xA0, 0x1C, 0x80, 0x04},
              kContinueCoD1[6] = {0x53, 0x68, 0x00, 0xED, 0x54, 0x00},
              kContinueUO[8] = {0x53, 0x6A, 0x01, 0x68, 0x70, 0x1E, 0x54, 0x00},
              kRestartCoD1[5] = {0x68, 0x00, 0xED, 0x54, 0x00}, kRestartUO[7] = {0x6A, 0x01, 0x68, 0x70, 0x1E, 0x54, 0x00};
void HookLoadGame(bool on)
{
    HookExe(on, g::A(0x448790, 0x44a970), g::uo ? kLoadGameUO : kLoadGameCoD1, 5, (void*)Hook_LoadGame, g_loadTramp[0],
            "loadgame");
    HookExe(on, g::A(0x448ac0, 0x44aca0), g::uo ? kContinueUO : kContinueCoD1, g::uo ? 8 : 6, (void*)Hook_LoadContinue,
            g_loadTramp[1], "loadgame_continue");
    // Reiniciar nivel: sin esto el remoto seguia en la partida vieja ("Server time went backwards") y no confirmaba
    // comandos; al llegar a 256 el host se cerraba armando "Server command overflow"
    HookExe(on, g::A(0x448a70, 0x44ac50), g::uo ? kRestartUO : kRestartCoD1, g::uo ? 7 : 5, (void*)Hook_LoadRestart,
            g_loadTramp[2], "loadgame_restart");
}
}  // namespace

// 1 = entidad de un jugador que no es el host (solo en el host; ver Hook_TouchPass)
extern "C" int __cdecl RemotePlayer(uint8_t* ent)
{
    if (!S || S->role != HOST || !ent || !g::sv_gentities || !g::sv_gentitySize) return 0;
    int n = (int)(ent - g::sv_gentities) / g::sv_gentitySize;
    return n >= 1 && n < g::MAX_CLIENTS && *(void**)(ent + g::GE_CLIENT);
}

// Un jugador usa un trigger_use (issue #11). Los scripts responden sobre level.player, el host: la caja de Panzerfaust
// de dawnville (maps/_load.gsc infinite_panzerfaust) se lo daba al host y le tiraba su arma. Con un remoto: el host
// toma el equipo del remoto mientras corre el script (sus decisiones de ranura y que arma tirar son las del remoto),
// el resultado pasa al remoto, con lo nuevo en la mano, y el host recupera el suyo.
static void CallTrigger(void* fn, uint8_t* trigger, uint8_t* player)  // G_Trigger: edi = disparador, esi = quien
{
    asm volatile("call *%2" : "+D"(trigger), "+S"(player) : "r"(fn) : "eax", "ecx", "edx", "memory");
}

extern "C" void __cdecl UseTriggerBy(uint8_t* trigger, uint8_t* player)
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game) return;
    if (!RemotePlayer(player) || !g_triggerTramp) {
        CallTrigger(game + G_TRIGGER_RVA, trigger, player);
        return;
    }
    if (g_useGive.swapped) return;  // otro remoto ya uso uno en este frame
    int n = (int)(player - g::sv_gentities) / g::sv_gentitySize;
    UseGive& u = g_useGive;
    ReadLoadout(g::PlayerState(0), u.host);
    ReadLoadout(g::PlayerState(n), u.mine);
    WriteLoadout(g::PlayerState(0), u.mine);
    u.n = n;
    u.swapped = true;
    u.swapTime = g::sv_time;
    u.hostSelect = CvarInt("cg_weaponSelect");
    u.until = GetTickCount() + 700;
    Log("jugador %d usa un disparador (%d): el script corre con su equipo", n,
        (int)(trigger - g::sv_gentities) / g::sv_gentitySize);
    CallTrigger(g_triggerTramp, trigger, player);
}

// ent useby(level.player) despues de que un remoto uso el disparador (bomber: "use_tg_turret waittill trigger;
// tg_turret useby(level.player)" subia al host a la torreta que eligio el remoto, issue #16): la usa el remoto
bool IsTurretEntity(uint8_t* ent) { return ent && (HasClassname(ent, "misc_turret") || HasClassname(ent, "misc_mg42")); }

// Torreta que otro jugador ya usa (UO): el remoto que activaba el disparador de al lado se subia igual, al host lo bajaba
// HostTurretUsers y lo mandaba a donde se subio el remoto, y al bajarse de la dorsal quedaba en un lugar falso, trabado
// (issue #21). El uso se saltea sacandole a la torreta su funcion de usar (+0x1c0, la que llama useby en
// uo_gamex86 0x20035942) por este frame; HostTurretUsers se la devuelve (g_useSkipped, definida arriba).
extern "C" uint8_t* __cdecl UseByUser(uint8_t* user, uint8_t* target)
{
    const UseGive& u = g_useGive;
    if (!user || user != g::Entity(0)) return user;
    if (!u.until || (int)(GetTickCount() - u.until) > 0) {
        // Sin un disparador recien usado por un remoto. Si la torreta queda lejos del host y al lado de un remoto, el que
        // la quiso usar es el remoto: en bomber el script subia al host, que estaba en la otra punta del avion, y al
        // bajarse volvia a donde estaba ("el cliente teletransporta al host entre torretas", issue #21).
        if (!g::uo || !IsTurretEntity(target)) return user;
        const float* at = (const float*)(target + g::GE_ORIGIN);
        float hostD = sqrtf(Dist2(at, (const float*)(g::PlayerState(0) + 0x14)));
        int who = 0;
        float best = 150;
        for (int n = 1; n < g::MAX_CLIENTS && hostD > 250; ++n) {
            if (!S->remote[n].active || !PlayerInGame(n) || S->downed[n]) continue;
            float d = sqrtf(Dist2(at, (const float*)(g::PlayerState(n) + 0x14)));
            if (d < best) best = d, who = n;
        }
        Log("useby del script sobre el host (entidad %d, a %.0f del host): %s %d", (int)(target - g::sv_gentities) / g::sv_gentitySize,
            hostD, who ? "es del jugador que esta al lado," : "la usa el jugador", who);
        return who ? g::Entity(who) : user;
    }
    if (!S->remote[u.n].active || !PlayerInGame(u.n)) return user;
    int t = target ? (int)(target - g::sv_gentities) / g::sv_gentitySize : -1;
    for (int m = 0; m < g::MAX_CLIENTS && target && !g_useSkipped; ++m) {
        if (m == u.n || !PlayerInGame(m) || !OnTurret(m) || *(int*)(g::PlayerState(m) + 0x5a4) != t) continue;
        g_useSkipped = target;
        g_useSkippedFn = *(int*)(target + 0x1c0);
        *(int*)(target + 0x1c0) = 0;
        Log("useby del script sobre el host (entidad %d): la usa el jugador %d, el %d no se sube", t, m, u.n);
        return user;
    }
    Log("useby del script sobre el host (entidad %d): lo usa el jugador %d, que activo el disparador",
        target ? (int)(target - g::sv_gentities) / g::sv_gentitySize : -1, u.n);
    return g::Entity(u.n);
}
extern "C" void* g_useByTramp;
void* g_useByTramp;
asm(R"(
.intel_syntax noprefix
.globl _Hook_UseBy
_Hook_UseBy:
    push eax
    push ecx
    push edx
    push edi
    push esi
    call _UseByUser
    add esp, 8
    mov esi, eax
    pop edx
    pop ecx
    pop eax
    jmp dword ptr [_g_useByTramp]
.att_syntax
)");
extern "C" void Hook_UseBy();

// turret getturretowner(): con la torreta en manos de un remoto (ver UseByUser) el script recibe al host. bomber
// pregunta si "el jugador" sigue en la torreta de arriba y si no, a los pocos avisos, falla la mision (issue #16).
// Gancho en "imul eax, eax, <tamano de gentity>" con eax = numero del due�o.
int g_turretUser, g_turretUserTime;  // remoto en la torreta que se acaba de consultar (0 = ninguno) y en que frame
extern "C" int __cdecl TurretOwnerFor(int owner)
{
    bool remote = owner >= 1 && owner < g::MAX_CLIENTS && RemotePlayer(g::Entity(owner));
    g_turretUser = remote ? owner : 0;
    g_turretUserTime = g::sv_time;
    return remote ? 0 : owner;
}
// attackButtonPressed() de level.player justo despues (player_sidegun_handler, player_dorsal_handler y
// player_tailgun_handler de bomber: "owner == level.player && level.player attackButtonPressed()" muestra la trazadora y
// el fogonazo): miraba el boton del host y con el remoto en la torreta solo salian cuando disparaba el host (issue #21).
// Vale el boton del que esta en esa torreta.
extern "C" uint8_t* __cdecl AttackButtonOf(uint8_t* ent)
{
    if (ent != g::Entity(0) || !g_turretUser || g_turretUserTime != g::sv_time) return ent;
    int n = g_turretUser;
    g_turretUser = 0;
    uint8_t* user = g::Entity(n);
    if (!RemotePlayer(user)) return ent;
    static DWORD last;
    if ((*(uint8_t*)(g::PlayerState(n) + 0x829c) & 1) && GetTickCount() - last > 5000) {
        last = GetTickCount();
        Log("torreta: dispara el jugador %d, el script ve su boton", n);
    }
    return user;
}
extern "C" void* g_attackButtonTramp;
void* g_attackButtonTramp;
asm(R"(
.intel_syntax noprefix
.globl _Hook_AttackButton
_Hook_AttackButton:
    push esi
    call _AttackButtonOf
    add esp, 4
    mov esi, eax
    jmp dword ptr [_g_attackButtonTramp]
.att_syntax
)");
extern "C" void Hook_AttackButton();
extern "C" void* g_turretOwnerTramp;
void* g_turretOwnerTramp;
asm(R"(
.intel_syntax noprefix
.globl _Hook_TurretOwner
_Hook_TurretOwner:
    push ecx
    push edx
    push eax
    call _TurretOwnerFor
    add esp, 4
    pop edx
    pop ecx
    jmp dword ptr [_g_turretOwnerTramp]
.att_syntax
)");
extern "C" void Hook_TurretOwner();

// Paso de disparadores del remoto (ver Hook_TouchPass): el del juego no corre para el, solo "Usar" en un trigger_use
// en el que este parado, como el host (al apretar, no mientras lo mantiene). usercmd del cliente +0x34 botones, 0x40 usar.
bool IsUseTrigger(uint8_t* ent) { return HasClassname(ent, "trigger_use"); }

extern "C" int __cdecl RemoteTouchPass(uint8_t* ent)
{
    if (!RemotePlayer(ent)) return 0;
    int n = (int)(ent - g::sv_gentities) / g::sv_gentitySize;
    static uint32_t lastButtons[g::MAX_CLIENTS];
    uint32_t b = *(uint32_t*)(g::Client(n) + 0x34);
    bool press = (b & 0x40) && !(lastButtons[n] & 0x40);
    lastButtons[n] = b;
    if (!press) return 1;
    // En una torreta, Usar es para la torreta (bajarse), no para los disparadores: en el SP el script de bomber volveria
    // a subir al jugador. Al remoto se le activaba el disparador de la torreta de arriba con el mismo Usar con que se
    // bajaba: la torreta quedaba sin dueno con el remoto marcado arriba y el host se cerraba (uo_gamex86 0x20023290 con
    // el cliente nulo, issue #16). UO: gclient +0x74 & 0x6000 = en una torreta (como lo mira 0x20019993).
    if (g::uo && (*(uint32_t*)(g::PlayerState(n) + 0x74) & 0x6000)) return 1;
    const float* o = (const float*)(g::PlayerState(n) + 0x14);
    for (int e = g::MAX_CLIENTS; e < g::sv_numEntities; ++e) {
        uint8_t* t = g::Entity(e);
        if (!IsUseTrigger(t)) continue;
        const float* mn = (const float*)(t + g::GE_ORIGIN - 24);  // r.absmin, r.absmax
        if (o[0] < mn[0] - 15 || o[0] > mn[3] + 15 || o[1] < mn[1] - 15 || o[1] > mn[4] + 15 || o[2] < mn[2] - 70 ||
            o[2] > mn[5])
            continue;
        UseTriggerBy(t, ent);
        break;
    }
    return 1;
}

// G_Trigger: 1 = lo activa un jugador que no es el host (ver Hook_Trigger)
extern "C" int __cdecl RemoteActivator(uint8_t* ent)
{
    if (!RemotePlayer(ent)) return 0;
    int n = (int)(ent - g::sv_gentities) / g::sv_gentitySize;
    static DWORD lastLog;
    if (GetTickCount() - lastLog > 10000) {
        lastLog = GetTickCount();
        Log("disparador del nivel pisado por el jugador %d: no cuenta (solo el host)", n);
    }
    return 1;
}

extern "C" void __cdecl HostBeforeLoad()
{
    if (S && S->role == HOST && CoopActive()) {
        Log("host: carga una partida, los remotos la cargan y vuelven");
        HostDropRemotes(g::CvarString("mapname"), true);
    }
}

namespace {

// ---------- joiner ----------

// Cargar el mapa del host y volver a entrar. "devmap" no carga en el acto: cooprejoin corria antes y pedia lugar con
// el mapa viejo; el host lo aceptaba (mismo nombre de mapa), y despues la recarga dejaba esa conexion colgada
// (lugar equivocado, "a reliable command was cycled out"). M_JOIN sale recien con el servidor local nuevo.
bool g_waitingReload;  // se pidio el devmap y el modulo de juego local todavia no se volvio a cargar
int g_loadsAtReload;

void ReloadLocalMap(const char* map)
{
    g_waitingReload = true;
    g_loadsAtReload = g_gameDllLoads;
    char cmd[128];
    snprintf(cmd, sizeof cmd, "devmap %s\ncooprejoin\n", map);
    g::Cbuf_AddText(cmd);
}

void JoinerSendJoin()
{
    S->lastJoinTry = GetTickCount();  // el reintento (cada 1 s) cuenta desde aca, se mande o no
    if (g_waitingReload) {
        if (g::sv_state != 2 || g_gameDllLoads == g_loadsAtReload) return;  // todavia carga el mapa local
        g_waitingReload = false;
    }
    Writer w(M_JOIN);
    w.Put<int>(*(int*)(g::clc_netchan + g::NC_QPORT));
    w.Put<int>(*(int*)(g::clc_netchan + g::NC_IN));
    w.Put<int>(g::clc_serverCommandSequence);
    w.Put<int>(g::clc_reliableSequence);
    const char* map = g::CvarString("mapname");  // el host contesta M_MAP si no es el suyo
    w.Put(map, (int)strlen(map) + 1);
    char name[lobby::NAME];  // para la lista del lobby
    MyName(name);
    w.Put(name, (int)strlen(name) + 1);
    SendTo(S->host, w.buf, w.len);
    S->lastJoinTry = GetTickCount();
}

void JoinerHijack()
{
    if (S->frozen) return;
    // sv_state 1 tambien sirve: al volver a entrar sin cerrar el juego el servidor local queda en 1 con el mapa
    // cargado, y pedir el mapa de nuevo era un ciclo sin fin
    if (g::sv_state == 0 || _stricmp(S->hostMap, g::CvarString("mapname")) != 0) {
        // sin el mapa del host cargado (o un error del motor lo cerro): cargarlo y volver a entrar
        Log("joiner: mapa local '%s' (servidor %d), cargo %s y vuelvo a entrar", g::CvarString("mapname"), g::sv_state,
            S->hostMap);
        S->role = NONE;
        ReloadLocalMap(S->hostMap);
        return;
    }
    FreeOldTrees();
    FreeLocalAnimInfos();
    FreeLocalDObjs();
    SaveLocalStates();                             // antes de que M_ENTS los pise (se reponen al cerrar el mapa local)
    S->frozen = true;                              // el servidor local queda solo para colision y assets
    HookVmCall(true);
    AllowLateModels(true);                         // antes de los configstrings del host
    *(int*)(g::Client(0) + g::CL_STATE) = 0;      // que no acumule comandos que nadie confirma
    for (int i = 0; i < g::MAX_CONFIGSTRINGS; ++i)
        if (strcmp(g::ConfigString(i), S->cs[i]) != 0) g::SV_SetConfigstring(i, S->cs[i]);
    int state = g::cls_state;
    g::CL_NetchanSetup(ToNet(S->host));
    g::cls_state = state;
    g::CL_ApplyConfigstrings(g::sv_configstrings);
    S->joined = true;
    Log("joiner: conectado al host como slot %d en %s", S->slot, S->hostMap);
    g::Com_Printf("^2COOP: connected to the host (player %d)\n", S->slot + 1);
}

// nombre de mapa que manda el host (va a la consola con devmap): solo letras, numeros, _ y -; si no, ""
const char* MapName(const Reader& r)
{
    static char name[64];
    name[0] = 0;
    int len = 0;
    for (const uint8_t* p = r.p; p < r.end && *p; ++p, ++len)
        if (len >= (int)sizeof name - 1 || !(isalnum(*p) || *p == '_' || *p == '-')) return name;
    if (r.p + len >= r.end) return name;  // sin terminador
    memcpy(name, r.p, len);
    name[len] = 0;
    return name;
}

void JoinerControl(uint8_t type, Reader r)
{
    switch (type) {
    case M_ACCEPT:
        if (S->joined) return;
        S->slot = r.Get<int>();
        snprintf(S->hostMap, sizeof S->hostMap, "%s", MapName(r));
        break;
    case M_FULL:
        g::Com_Printf("^1COOP: the host is full (4 players)\n");
        CoopStatus("The host already has 4 players.");
        S->role = NONE;
        ClearLobbyUi();
        break;
    case lobby::M_LOBBY:
        JoinerLobby(r);
        break;
    case M_MAP: {  // el host esta en otro mapa: cargarlo y volver a pedir lugar
        const char* map = MapName(r);
        if (S->joined || S->role != JOINER || !*map) return;
        if (!_stricmp(map, g::CvarString("mapname"))) return;  // respuesta vieja (pedidos en cola mientras el host cargaba)
        snprintf(S->hostMap, sizeof S->hostMap, "%s", map);
        S->role = NONE;  // hasta cooprejoin
        Log("joiner: el host esta en %s, lo cargo y vuelvo a entrar", map);
        g::Com_Printf("^3COOP: the host is on %s, loading...\n", map);
        CoopStatus("Host found: loading %s...", map);
        ReloadLocalMap(map);
        break;
    }
    case M_CS:
        while (r.p + 4 <= r.end) {
            int i = r.Get<uint16_t>(), l = r.Get<uint16_t>();
            if (i >= g::MAX_CONFIGSTRINGS || l > 1000 || r.p + l > r.end) break;
            memcpy(S->cs[i], r.p, l);
            S->cs[i][l] = 0;
            r.p += l;
        }
        break;
    case M_CSDONE: {
        int sent = r.Get<uint16_t>(), have = 0;
        if (S->joined || !S->hostMap[0]) break;
        for (const auto& s : S->cs) have += s[0] != 0;
        if (r.Ok() && have < sent) {  // se perdio una parte: el reintento de M_JOIN la vuelve a pedir
            Log("joiner: hay %d de %d configstrings, se pide de nuevo", have, sent);
            break;
        }
        Log("joiner: gamestate completo (%d configstrings)", have);
        JoinerHijack();
        break;
    }
    case M_DOBJ:
        if (S->joined) JoinerApplyDObj(r);
        break;
    case M_BYE:
        JoinerLeave("The host closed the co-op game.");
        break;
    case M_ANIM:
        if (S->joined) JoinerApplyAnims(r);
        break;
    case M_RELOAD: {
        // El host carga un mapa: el checkpoint (su reloj retrocede y el cgame de aca cortaria con "Server time went
        // backwards") o el nivel siguiente. Se hace como al entrar: ese mapa local y despues unirse (cooprejoin).
        // Los DObj propios no se liberan: el servidor local corre un frame mas antes del devmap y le pide al motor
        // esos DObj (trap -> 0x449bf0 se caia), y despues el devmap limpia esa memoria. Solo se olvidan.
        if (!S->joined) return;
        const char* map = MapName(r);
        bool newMap = *map && _stricmp(map, S->hostMap) != 0;
        if (*map) snprintf(S->hostMap, sizeof S->hostMap, "%s", map);
        KeepOldTrees();
        memset(S->ownTree, 0, sizeof S->ownTree);
        S->joined = S->frozen = false;
        AllowLateModels(false);
        S->role = NONE;  // hasta cooprejoin: no se manda nada mientras carga
        memset(S->downed, 0, sizeof S->downed);
        Log("joiner: el host carga %s (%s), lo cargo y vuelvo a entrar", S->hostMap, newMap ? "nivel nuevo" : "checkpoint");
        if (newMap) g::Com_Printf("^3COOP: the host moved on to %s, loading...\n", S->hostMap);
        else g::Com_Printf("^3COOP: the host went back to the last checkpoint, reconnecting...\n");
        ReloadLocalMap(S->hostMap);
        break;
    }
    case M_DOWNED: {
        uint8_t mask = r.Get<uint8_t>();
        for (int m = 0; m < g::MAX_CLIENTS; ++m) {
            bool d = mask >> m & 1;
            if (d == S->downed[m]) continue;
            S->downed[m] = d;
            DownedMessage(m, d, S->slot);
        }
        g_team = r.Get<uint8_t>();
        for (auto& p : g_teamPos)
            for (float& v : p) v = r.Get<float>();
        if (!r.Ok()) g_team = 0;
        uint8_t compass = r.Get<uint8_t>();
        if (r.Ok() && g::Cvar_FindVar("cg_hudcompassvisible") && (CvarInt("cg_hudcompassvisible") != 0) != (compass != 0)) {
            g::Cvar_Set("cg_hudcompassvisible", compass ? "1" : "0");
            Log("joiner: brujula %s, como el host", compass ? "visible" : "oculta");
        }
        break;
    }
    case M_ENTS: {
        if (!S->joined || !g::sv_gentities) return;  // sin servidor local (se cerro el mapa) no hay donde copiar
        int count = r.Get<uint16_t>();
        for (int k = 0; k < count && r.p + 2 + g::ENTSTATE_SIZE <= r.end; ++k) {
            int e = r.Get<uint16_t>();
            if (e < g::MAX_GENTITIES) memcpy(g::Entity(e), r.p, g::ENTSTATE_SIZE);
            r.p += g::ENTSTATE_SIZE;
        }
        break;
    }
    }
}

// Remoto conectado: M_PING al host cada segundo (con el menu abierto no salen usercmds) y, si el host no manda
// nada en HOST_TIMEOUT (se cerro o se corto), vuelta al menu principal.
void JoinerKeepAlive()
{
    if (!S->joined) return;
    DWORD now = GetTickCount();
    static DWORD lastPing;
    if (now - lastPing > 1000) {
        Writer w(M_PING);
        SendTo(S->host, w.buf, w.len);
        lastPing = now;
    }
    if (!g_hostSeen) g_hostSeen = now;  // nucleo recien recargado
    if (now - g_hostSeen < HOST_TIMEOUT) return;
    Log("joiner: el host no responde hace %lu ms, vuelvo al menu", now - g_hostSeen);
    JoinerLeave("Lost connection to the host.");
}

// Vuelta al menu principal. Los DObj propios se olvidan (como en M_RELOAD): el servidor local corre hasta que
// "disconnect" lo cierra y le pediria al motor los que se liberaran.
void JoinerLeave(const char* why)
{
    for (int e = 0; e < g::MAX_GENTITIES; ++e)
        if (S->ownTree[e]) JoinerFreeDObj(e);
    S->joined = S->frozen = false;
    AllowLateModels(false);
    S->role = NONE;
    HookCgame(false);  // como un juego recien abierto: si no, el mapa local no termina de cargar al volver a entrar
    HookUsercmd(false);
    g_hostSeen = 0;
    memset(S->downed, 0, sizeof S->downed);
    ClearLobbyUi();
    Log("joiner: fuera (%s)", why);
    g::Com_Printf("^3COOP: %s\n", why);
    CoopStatus("%s", why);
    g::Cbuf_AddText("disconnect\n");
}

// ---------- Steam (steam.h) ----------

// "Unirse a la partida" desde la lista de amigos de Steam: el texto viene del rich presence de otro, asi que
// solo se acepta exactamente "+coopjoin steam:<numero>"
void OnSteamJoin(const char* connect)
{
    const char* id = connect + strlen("+coopjoin steam:");
    if (strncmp(connect, "+coopjoin steam:", strlen("+coopjoin steam:")) || !*id || strspn(id, "0123456789") != strlen(id)) {
        Log("steam: pedido de union ignorado: '%.64s'", connect);
        return;
    }
    char cmd[64];
    snprintf(cmd, sizeof cmd, "coopjoin steam:%s\n", id);
    g::Cbuf_AddText(cmd);
}

// botones "Unirse a <amigo>" del menu desde el k-esimo: ocultos (el menu los esconde con coop_friendid = "0")
void HideFriendButtons(int k)
{
    for (; k <= 3; ++k) {
        char var[32];
        snprintf(var, sizeof var, "ui_coop_friend%d", k);
        g::Cvar_Set(var, "");
        snprintf(var, sizeof var, "coop_friendid%d", k);
        g::Cvar_Set(var, "0");
    }
}

// Cada frame: Steam (se reintenta si se abre despues), callbacks, rich presence del host y, cada 2 s, los
// amigos anfitriones para el menu Cooperativo (cvars ui_coop_friend1..3 = texto, coop_friendid1..3 = SteamID).
void SteamFrame()
{
    static bool wasUp, presence, triedOnce;
    bool up = steam::Start();
    if (up != wasUp || !triedOnce) {
        if (up) Log("steam: listo como '%s' (%I64u)", steam::Name(steam::MyId()), steam::MyId());
        else Log("steam: no disponible (%s), solo por IP", steam::error);
        if (!up) {
            g::Cvar_Set("ui_coop_steam", "Steam is closed: you can only join by IP.");
            HideFriendButtons(1);
        }
        wasUp = up;
        triedOnce = true;
    }
    if (!up) return;
    steam::Poll(OnSteamJoin);
    if ((S->role == HOST) != presence) {  // al crear partida y al dejar de ser anfitrion (coopleave)
        presence = S->role == HOST;
        char connect[64];
        snprintf(connect, sizeof connect, "+coopjoin steam:%I64u", steam::MyId());
        steam::SetPresence("codcoop", presence ? "host" : "");
        steam::SetPresence("connect", presence ? connect : "");
        steam::SetPresence("status", presence ? "Hosting CoD Coop" : "");
    }
    static DWORD lastScan;
    if (GetTickCount() - lastScan < 2000) return;
    lastScan = GetTickCount();
    struct { char text[3][96], id[3][24]; } now = {};
    static decltype(now) prev = {{"-"}};
    if (g_lobbyUi) {  // en un lobby la ventana muestra los jugadores en ese lugar; al salir se arma de nuevo
        HideFriendButtons(1);
        prev = {{"-"}};
        return;
    }
    int found = 0;
    steam::ForEachHost([&](uint64_t id) {
        if (found == 3) return;
        char name[64];
        steam::Latin1(steam::Name(id), name, sizeof name);
        snprintf(now.text[found], sizeof now.text[found], "Join %s", name);
        snprintf(now.id[found], sizeof now.id[found], "%I64u", id);
        ++found;
    });
    if (!memcmp(&now, &prev, sizeof now)) return;  // solo si cambio la lista: Cvar_Set lo anuncia en la consola
    prev = now;
    for (int k = 0; k < 3; ++k) {
        char var[32];
        snprintf(var, sizeof var, "ui_coop_friend%d", k + 1);
        g::Cvar_Set(var, now.text[k]);
        snprintf(var, sizeof var, "coop_friendid%d", k + 1);
        g::Cvar_Set(var, now.id[k][0] ? now.id[k] : "0");
    }
    g::Cvar_Set("ui_coop_steam", found ? "Steam friends hosting a game:" : "Steam: none of your friends is hosting yet.");
}

// ---------- comandos de consola ----------

void Cmd_CoopHost()
{
    int port = g::cmd_argc > 1 ? atoi(g::Argv(1)) : 28960;
    if (!OpenSocket(port)) {
        g::Com_Printf("^1COOP: could not open UDP port %d\n", port);
        CoopStatus("Could not open UDP port %d (is another program using it?)", port);
        return;
    }
    if (S->role != HOST) g_lobby.Clear();
    S->role = HOST;
    g_lobbyDirty = true;
    g::Com_Printf("^2COOP: hosting on port %d. Others: coopjoin <your ip>\n", port);
    CoopStatus("Hosting (UDP port %d). Now choose New Game or Load Game; others join with your IP%s.", port,
               steam::up ? " or through Steam" : "");
}

// coopjoin <ip>[:puerto]; sin argumento usa la IP escrita en el menu Cooperativo (cvar coop_ip)
void Cmd_CoopJoin()
{
    const char* target = g::cmd_argc > 1 ? g::Argv(1) : g::CvarString("coop_ip");
    if (!*target) {
        g::Com_Printf("usage: coopjoin <ip>[:port]\n");
        CoopStatus("Type the host's IP.");
        return;
    }
    char host[128];
    strncpy(host, target, sizeof host - 1);
    host[sizeof host - 1] = 0;
    if (!OpenSocket(0)) return;
    if (!_strnicmp(host, "steam:", 6)) {  // coopjoin steam:<SteamID> (boton del menu o "Unirse a la partida" de Steam)
        uint64_t id = _strtoui64(host + 6, nullptr, 10);
        if (!steam::up || !id) {
            g::Com_Printf("^1COOP: %s\n", steam::up ? "usage: coopjoin steam:<SteamID>" : "Steam is not running");
            CoopStatus(steam::up ? "That Steam friend is not valid." : "Steam is not running.");
            return;
        }
        S->host = steam::Addr(S->steamPeer, id);
        steam::Latin1(steam::Name(id), host, sizeof host);
    } else {
        int port = 28960;
        if (char* c = strchr(host, ':')) { *c = 0; port = atoi(c + 1); }
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) {
            g::Com_Printf("^1COOP: could not find '%s'\n", host);
            CoopStatus("Could not find '%s'.", host);
            return;
        }
        S->host = *(sockaddr_in*)res->ai_addr;
        S->host.sin_port = htons((u_short)port);
        freeaddrinfo(res);
    }
    S->role = JOINER;
    S->joined = false;
    S->hostMap[0] = 0;
    g_waitingReload = false;  // desde el menu: sin mapa local, el host contesta M_MAP
    memset(S->cs, 0, sizeof S->cs);  // el gamestate se junta de los M_CS de este intento
    JoinerSendJoin();
    if (steam::IsAddr(S->host)) {
        g::Com_Printf("COOP: joining %s via Steam...\n", host);
        CoopStatus("Looking for %s via Steam... (they must have chosen Host game and be playing)", host);
    } else {
        g::Com_Printf("COOP: joining %s:%d...\n", host, ntohs(S->host.sin_port));
        CoopStatus("Looking for the host at %s:%d... (they must have chosen Host game and be playing)",
                   host, ntohs(S->host.sin_port));
    }
}

// coopleave: boton "Desconectarse" del menu Cooperativo. El que se une vuelve al menu principal; el host suelta a
// todos y deja de ser anfitrion (la partida sigue para el solo). M_BYE avisa al otro lado para que no espere el corte.
void Cmd_CoopLeave()
{
    Writer w(M_BYE);
    if (S->role == JOINER) {
        for (int k = 0; k < 3; ++k) SendTo(S->host, w.buf, w.len);  // UDP: el host atiende el primero
        JoinerLeave("You left the co-op game.");
    } else if (S->role == HOST) {
        for (int i = 0; i < g_lobby.n; ++i)  // los que esperan en el menu (a los de adentro les llega dos veces: nada)
            for (int k = 0; k < 3; ++k) SendTo(g_lobby.e[i].addr, w.buf, w.len);
        for (int n = 1; n < g::MAX_CLIENTS; ++n) {
            if (!S->remote[n].active) continue;
            for (int k = 0; k < 3; ++k) SendTo(S->remote[n].addr, w.buf, w.len);
            if (PlayerInGame(n)) HostDropRemote(n);
            S->remote[n].active = false;
        }
        g_lobby.Clear();
        ClearLobbyUi();
        S->role = NONE;
        g_noPause = false;
        SkipUiPauseCheck(false);  // el menu vuelve a pausar como en el SP
        CoopStatus("You stopped hosting: the game goes on just for you.");
    } else {
        CoopStatus("You are not in a co-op game.");
    }
}

// coopjoinfriend <1..3>: boton "Unirse a <amigo>" del menu (SteamID en coop_friendid<n>, ver SteamFrame)
void Cmd_CoopJoinFriend()
{
    char var[32], cmd[64];
    snprintf(var, sizeof var, "coop_friendid%d", atoi(g::Argv(1)));
    const char* id = g::CvarString(var);
    if (!*id || !strcmp(id, "0")) return;
    snprintf(cmd, sizeof cmd, "coopjoin steam:%s\n", id);
    g::Cbuf_AddText(cmd);
}

// despues de recargar el mapa por M_RELOAD: volver a unirse al mismo host (lo reintenta cada 1 s)
void Cmd_CoopRejoin()
{
    if (S->sock == INVALID_SOCKET || S->role != NONE || !S->host.sin_port) return;
    S->role = JOINER;
    S->joined = false;
    S->hostMap[0] = 0;
    memset(S->cs, 0, sizeof S->cs);
    JoinerSendJoin();
    g::Com_Printf("COOP: rejoining...\n");
}

// Pruebas sin teclado: lo que se escriba en codcoop.cmd (o codcoop_join.cmd) va a la consola.
void PollCmdFile()
{
    static DWORD last;
    static char path[MAX_PATH];
    if (GetTickCount() - last < 250) return;
    last = GetTickCount();
    if (!path[0]) {
        GetModuleFileNameA(nullptr, path, MAX_PATH);
        strcpy(strrchr(path, '\\') + 1, strstr(GetCommandLineA(), "+coopjoin") ? "codcoop_join.cmd" : "codcoop.cmd");
    }
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char text[2048];
    size_t n = fread(text, 1, sizeof text - 2, f);
    fclose(f);
    remove(path);
    text[n] = 0;
    strcat(text, "\n");
    Log("cmd: %s", text);
    g::Cbuf_AddText(text);
}

void Cmd_CoopInfo()
{
    uint8_t* gameClients = g::sv_gameClients;
    int gameClientSize = g::sv_gameClientSize;
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (!g::svs_clients || !gameClients) break;
        const float* o = (const float*)(gameClients + n * gameClientSize + 0x14);  // ps.origin
        const int* uc = (const int*)(g::Client(n) + 0x30);  // lastUsercmd
        const int* ps = (const int*)(gameClients + n * gameClientSize);
        Log("slot %d: state=%d ps.origin=(%.0f %.0f %.0f) pm_type=%d health=%d eFlags=%08x viewlocked=%d/%d "
            "commandTime=%d ucmd=%d %08x %08x",
            n, *(int*)(g::Client(n) + g::CL_STATE), o[0], o[1], o[2], ps[1], ps[0x39], ps[(g::uo ? 0x74 : 0x70) / 4],
            ps[(g::uo ? 0x5a0 : 0x35c) / 4], ps[(g::uo ? 0x5a4 : 0x360) / 4], ps[0], uc[0], uc[1], uc[5]);
        g::Com_Printf("slot %d: state=%d origin=(%.0f %.0f %.0f)\n", n, *(int*)(g::Client(n) + g::CL_STATE), o[0], o[1], o[2]);
    }
    // que tiene distinto el ps del jugador 2 respecto del host (primeros 0x400 bytes)
    if (gameClients && *(int*)(g::Client(1) + g::CL_STATE) == 1) {
        const int* a = (const int*)gameClients;
        const int* b = (const int*)(gameClients + gameClientSize);
        char line[1024];
        int len = 0;
        for (int i = 0; i < 0x100 && len < 900; ++i)
            if (a[i] != b[i]) len += snprintf(line + len, sizeof line - len, " +%x:%x/%x", i * 4, a[i], b[i]);
        Log("ps distinto (host/remoto):%s", line);
    }
}

// lleva al jugador n al lado del host (ps.origin; el juego lo copia a la entidad en el proximo think)
void Cmd_CoopBring()
{
    int n = atoi(g::Argv(1));
    uint8_t* gameClients = g::sv_gameClients;
    int size = g::sv_gameClientSize;
    if (n < 1 || n >= g::MAX_CLIENTS || !gameClients) return;
    float* dst = (float*)(gameClients + n * size + 0x14);
    const float* src = (const float*)(gameClients + 0x14);
    dst[0] = src[0] + 48;
    dst[1] = src[1];
    dst[2] = src[2] + 8;
    if (g::cmd_argc >= 5)  // cooptp-style: coopbring n x y z
        for (int i = 0; i < 3; ++i) dst[i] = (float)atof(g::Argv(2 + i));
    memset(dst + 3, 0, 12);  // velocidad
    Log("coopbring %d -> (%.0f %.0f %.0f)", n, dst[0], dst[1], dst[2]);
}

// Lista los DObj del servidor: modelos, arbol de animacion y nodos activos (para el tramo 2).
void Cmd_CoopDObj()
{
    const int16_t* serverObjMap = g::serverObjMap;
    int shown = 0;
    for (int e = 0; e < g::MAX_GENTITIES && shown < 60; ++e) {
        if (!serverObjMap[e]) continue;
        uint8_t* d = g::dobjPool + serverObjMap[e] * g::DOBJ_SIZE;
        char models[512];
        int len = 0;
        int nm = d[0x16];
        for (int i = 0; i < nm && i < 8; ++i) {
            uint8_t* m = *(uint8_t**)(d + g::DO_MODELS + i * 4);
            len += snprintf(models + len, sizeof models - len, " %s(p%d f%x o%d)", m ? SafeStr(*(char**)m) : "null",
                            d[g::DO_PARENTS + i], *(uint16_t*)(d + g::DO_FLAGS + i * 2), d[g::DO_ORDER + i]);
        }
        uint8_t* tree = *(uint8_t**)d;
        int active = 0, size = 0;
        const char* animName = "-";
        if (tree) {
            uint8_t* xanim = *(uint8_t**)tree;
            size = *(int*)(xanim + 4);
            animName = SafeStr(*(char**)xanim);
            for (int i = 0; i < size; ++i)
                if (*(uint16_t*)(tree + g::TREE_INFO + i * 2)) ++active;
        }
        const float* org = (const float*)(g::Entity(e) + 0xe0);  // r.currentOrigin
        Log("dobj ent %d (%.0f %.0f %.0f): modelos %d:%s arbol %p anims '%s' n=%d activos=%d u12=%d", e, org[0], org[1], org[2],
            nm, models, tree, animName, size, active, *(uint16_t*)(d + 0x12));
        // estado de cada nodo activo: cliente (tiempo, goalTime, goalWeight, weight, rate) / servidor (lo mismo)
        for (int i = 0; tree && e < g::MAX_CLIENTS && i < size; ++i) {
            uint16_t idx = *(uint16_t*)(tree + g::TREE_INFO + i * 2);
            if (!idx) continue;
            const float* f = (const float*)(g::xanimInfo + idx * 0x44);
            Log("  nodo %d: cli t=%.2f %.2f gt=%.2f gw=%.2f w=%.2f r=%.2f | srv t=%.2f %.2f gt=%.2f gw=%.2f w=%.2f r=%.2f", i, f[7],
                f[8], f[10], f[11], f[12], f[13], f[14], f[15], f[17], f[18], f[19], f[20]);
        }
        ++shown;
    }
    Log("dobj: %d infos de animacion en uso", *(int*)g::xanimInfo);
}

// prueba: coopgod <n> [0|1] -> el host le mantiene la vida al maximo al jugador n
void Cmd_CoopGod()
{
    int n = atoi(g::Argv(1));
    if (n < 0 || n >= g::MAX_CLIENTS) return;
    S->god[n] = g::cmd_argc > 2 ? atoi(g::Argv(2)) != 0 : !S->god[n];
    Log("coopgod %d = %d", n, S->god[n]);
}

// prueba: cooplook <n> <ent> -> jugador n a 150 unidades de la entidad y mirandola.
// La vista es SHORT2ANGLE(cmd.angles + ps.delta_angles): se ajusta delta_angles (ps+0x48, como Q3).
void Cmd_CoopLook()
{
    int n = atoi(g::Argv(1)), e = atoi(g::Argv(2));
    float dist = g::cmd_argc > 3 ? (float)atof(g::Argv(3)) : 150;
    if (n < 0 || n >= g::MAX_CLIENTS || e < 0 || e >= g::MAX_GENTITIES || !g::sv_gameClients) return;
    uint8_t* ps = g::PlayerState(n);
    const float* t = (const float*)(g::Entity(e) + g::GE_ORIGIN);  // r.currentOrigin
    float* o = (float*)(ps + 0x14);
    float dx = o[0] - t[0], dy = o[1] - t[1], len = sqrtf(dx * dx + dy * dy);
    if (len < 1) dx = -1, dy = 0, len = 1;
    o[0] = t[0] + dx / len * dist;
    o[1] = t[1] + dy / len * dist;
    o[2] = t[2] + 8;
    memset(ps + 0x20, 0, 12);  // velocidad
    float yaw = atan2f(-dy, -dx) * 180.0f / 3.14159265f;
    const int* cmdAngles = (const int*)(ps + g::GC_CMD + 8);  // gclient.pers.cmd.angles
    int* delta = (int*)(ps + g::PS_DELTA_ANGLES);
    float pitch = g::cmd_argc > 4 ? (float)atof(g::Argv(4)) : 0;  // positivo = hacia abajo
    delta[0] = ((int)(pitch * 65536 / 360) & 0xffff) - cmdAngles[0];
    delta[1] = ((int)(yaw * 65536 / 360) & 0xffff) - cmdAngles[1];
    Log("cooplook %d -> ent %d en (%.0f %.0f %.0f), yaw %.0f", n, e, o[0], o[1], o[2], yaw);
}

// prueba: coopstate <ent> -> vuelca el entityState (0x9c bytes) como enteros y floats
void Cmd_CoopState()
{
    int e = atoi(g::Argv(1));
    if (e < 0 || e >= g::MAX_GENTITIES || !g::sv_gentities) return;
    const uint8_t* st = g::Entity(e);
    const float* org = (const float*)(st + g::GE_ORIGIN);
    Log("state %d (r.currentOrigin %.1f %.1f %.1f):", e, org[0], org[1], org[2]);
    for (int i = 0; i < g::ENTSTATE_SIZE; i += 16) {
        char line[256];
        int len = snprintf(line, sizeof line, "  +%02x:", i);
        for (int k = i; k < i + 16 && k < g::ENTSTATE_SIZE; k += 4)
            len += snprintf(line + len, sizeof line - len, " %08x(%.1f)", *(const uint32_t*)(st + k), *(const float*)(st + k));
        Log("%s", line);
    }
    // centity del cgame (cg_entities 0x3012adc0, 0x178 c/u): +0 currentState, +0x138 currentValid, +0x150 lerpOrigin
    if (uint8_t* cg = g::uo ? nullptr : (uint8_t*)GetModuleHandleA("cgamex86.dll")) {  // UO: centity sin ubicar
        const uint8_t* cent = cg + 0x12adc0 + e * 0x178;
        const float* lo = (const float*)(cent + 0x150);
        Log("cent %d: eType %d eFlags %x valid %d lerpOrigin (%.1f %.1f %.1f) lerpAngles (%.1f %.1f %.1f) dobjCliente %d", e,
            cent[0], *(const int*)(cent + 0x10), *(const int*)(cent + 0x138), lo[0], lo[1], lo[2], lo[3], lo[4], lo[5],
            g::clientObjMap[e]);
    }
}

// prueba: coopcmd <n> -> ultimo usercmd del cliente n (client_t+0x30, 11 dwords)
// prueba: coopent <n> -> gentity n entera (0x2c8 bytes) en una linea, para comparar antes/despues
void Cmd_CoopCmd()
{
    int n = atoi(g::Argv(1));
    if (n < 0 || n >= g::MAX_CLIENTS || !g::svs_clients) return;
    const uint32_t* c = (const uint32_t*)(g::Client(n) + 0x30);
    Log("usercmd %d: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", n, c[0], c[1], c[2], c[3], c[4], c[5], c[6],
        c[7], c[8], c[9], c[10]);
}

// prueba: coopuses -> trigger_use del nivel con su caja (r.absmin/absmax, antes de r.currentOrigin); coopuse <n> <ent>
// -> el jugador n usa ese disparador (como el juego al apretar Usar, ver UseTriggerBy)
// prueba: coopfind <nombre> -> entidades con ese classname o targetname (+0x182, UO +0x18a): origen y caja
void Cmd_CoopFind()
{
    if (!g::sv_gentities || g::cmd_argc < 2) return;
    const char* want = g::Argv(1);
    for (int e = 0; e < g::sv_numEntities; ++e) {
        uint8_t* ent = g::Entity(e);
        uint16_t tn = *(uint16_t*)(ent + (g::uo ? 0x18a : 0x182));
        const char* target = tn ? SafeStr((const char*)(g::sl_pool + tn * 8 + 4)) : "";
        if (!HasClassname(ent, want) && strcmp(target, want)) continue;
        const float* o = (const float*)(ent + g::GE_ORIGIN);
        const float* mn = (const float*)(ent + g::GE_ORIGIN - 24);
        Log("coopfind %s: %d en (%.0f %.0f %.0f), caja (%.0f %.0f %.0f) - (%.0f %.0f %.0f)", want, e, o[0], o[1], o[2],
            mn[0], mn[1], mn[2], mn[3], mn[4], mn[5]);
    }
}

// prueba: coopload -> arma en la mano y armas de cada jugador, cg_weaponSelect del host y armas tiradas en el piso
void Cmd_CoopLoad()
{
    if (!g::sv_gentities) return;
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (n && !PlayerInGame(n)) continue;
        Loadout l;
        ReadLoadout(PlayerState(n), l);
        char list[256];
        int len = 0;
        for (int w = 1; w < g::MAX_WEAPONS && len < 240; ++w)
            if (HasWeapon(l, w)) len += snprintf(list + len, sizeof list - len, " %d", w);
        list[len] = 0;
        Log("carga %d: en la mano %d, armas%s", n, l.weapon, list);
    }
    int ground = 0;
    for (int e = g::MAX_CLIENTS; e < g::sv_numEntities; ++e) {
        uint16_t cls = *(uint16_t*)(g::Entity(e) + (g::uo ? 0x134 : 0x12e));
        const char* name = cls ? SafeStr((const char*)(g::sl_pool + cls * 8 + 4)) : "";
        if (strncmp(name, "weapon_", 7)) continue;
        const float* o = (const float*)(g::Entity(e) + g::GE_ORIGIN);
        Log("piso %d: %s (%.0f %.0f %.0f)", e, name, o[0], o[1], o[2]);
        ++ground;
    }
    Log("carga: cg_weaponSelect %d, %d armas en el piso", CvarInt("cg_weaponSelect"), ground);
}

void Cmd_CoopUses()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game || !g::sv_gentities) return;
    for (int e = 0; e < g::sv_numEntities; ++e) {
        uint8_t* ent = g::Entity(e);
        if (!IsUseTrigger(ent)) continue;
        const float* mn = (const float*)(ent + g::GE_ORIGIN - 24);
        Log("trigger_use %d: (%.0f %.0f %.0f) - (%.0f %.0f %.0f)", e, mn[0], mn[1], mn[2], mn[3], mn[4], mn[5]);
    }
}
// prueba (CoD1): cooppickup <n> <classname> [sin] -> el jugador n agarra con Usar la primera entidad con ese classname
// (Touch_Item RVA 0x1b500, cdecl(objeto, jugador, 0); ent+0x12a = 1 como su envoltorio). Con "sin" la llamada corre sin
// Hook_PickupSelect, como antes del arreglo.
void Cmd_CoopPickup()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    int n = atoi(g::Argv(1));
    const char* want = g::Argv(2);
    bool raw = !strcmp(g::Argv(3), "sin");
    if (!game || g::uo || n < 0 || n >= g::MAX_CLIENTS || !g::sv_gentities) return;
    for (int e = g::MAX_CLIENTS; e < g::sv_numEntities; ++e) {
        uint8_t* ent = g::Entity(e);
        uint16_t cls = *(uint16_t*)(ent + 0x12e);
        if (!cls || strcmp(SafeStr((const char*)(g::sl_pool + cls * 8 + 4)), want)) continue;
        uint8_t* pick = game + PICKUP_SELECT_CALL_RVA;
        if (raw) hook::PatchRel32((uintptr_t)pick, game + WEAPON_SELECT_RVA);
        uint8_t* prevVM = g::currentVM;
        int prevIn = g::inGameCall;
        g::currentVM = g::gvm;
        g::inGameCall = 1;
        int before = CvarInt("cg_weaponSelect");
        ent[0x12a] = 1;
        ((void(__cdecl*)(uint8_t*, uint8_t*, int))(game + 0x1b500))(ent, g::Entity(n), 0);
        Log("cooppickup %d: %s (entidad %d)%s: cg_weaponSelect del host %d -> %d", n, want, e, raw ? " sin el arreglo" : "",
            before, CvarInt("cg_weaponSelect"));
        g::currentVM = prevVM;
        g::inGameCall = prevIn;
        if (raw) hook::PatchRel32((uintptr_t)pick, (void*)Hook_PickupSelect);
        return;
    }
    Log("cooppickup: no hay %s", want);
}
void Cmd_CoopUse()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    int n = atoi(g::Argv(1)), e = atoi(g::Argv(2));
    if (!game || n < 0 || n >= g::MAX_CLIENTS || e <= 0 || e >= g::sv_numEntities || !IsUseTrigger(g::Entity(e))) return;
    uint8_t* prevVM = g::currentVM;
    int prevIn = g::inGameCall;
    g::currentVM = g::gvm;
    g::inGameCall = 1;
    Log("coopuse %d %d", n, e);
    UseTriggerBy(g::Entity(e), g::Entity(n));
    g::currentVM = prevVM;
    g::inGameCall = prevIn;
}

void Cmd_CoopEnt()
{
    int e = atoi(g::Argv(1));
    if (e < 0 || e >= g::MAX_GENTITIES || !g::sv_gentities) return;
    const uint32_t* p = (const uint32_t*)g::Entity(e);
    char line[4096];
    int len = 0;
    for (int i = 0; i < g::sv_gentitySize / 4; ++i) len += snprintf(line + len, sizeof line - len, " %x:%x", i * 4, p[i]);
    Log("ent %d:%s", e, line);
}

// prueba: cooplists -> revisa las listas circulares de nodos de cada entidad (gentity+0x2b6 cabeza, flag 0x1000;
// nodos de 8 bytes {u16 tipo, u16 clave, u16 anterior, u16 siguiente} en *(gamex86 + 0x2dc1c0)). Si una queda
// rota, G_FreeEntity (al cargar partida) da vueltas para siempre.
void Cmd_CoopLists()
{
    uint8_t* game = (uint8_t*)GetModuleHandleA(g::GameDll());
    if (!game || !g::sv_gentities || g::uo) return;  // UO: nodos de caminos sin ubicar
    uint8_t* nodes = *(uint8_t**)(game + 0x2dc1c0);
    int bad = 0, lists = 0;
    for (int e = 0; e < g::sv_numEntities; ++e) {
        uint8_t* ent = g::Entity(e);
        uint16_t head = *(uint16_t*)(ent + 0x2b6);
        if (!head) continue;
        ++lists;
        uint16_t cur = head;
        int steps = 0;
        bool ok = true;
        do {
            uint16_t next = *(uint16_t*)(nodes + cur * 8 + 6);
            if (!next || *(uint16_t*)(nodes + next * 8 + 4) != cur || ++steps > 4096) { ok = false; break; }
            cur = next;
        } while (cur != head);
        if (!ok) {
            ++bad;
            Log("lista rota: ent %d (eType %d flags %x) cabeza %x en el nodo %x tras %d pasos", e, ent[0],
                *(int*)(ent + 0x134), head, cur, steps);
        }
    }
    Log("cooplists: %d listas, %d rotas", lists, bad);
}

// prueba: coopanims <texto> -> hojas del arbol generic_human cuyo nombre contiene el texto.
// XAnim: +0 nombre, +4 cantidad, +8 nodos de 8 bytes {u16 hijos, u16 padre, hoja: XAnimParts* (nombre en +0)}
void Cmd_CoopAnims()
{
    uint8_t* x = FindXAnim("generic_human.atr");
    if (!x) return;
    const char* filter = g::Argv(1);
    int size = *(int*)(x + 4), shown = 0;
    for (int i = 0; i < size && shown < 200; ++i) {
        uint8_t* node = x + 8 + i * 8;
        if (*(uint16_t*)node) continue;  // no es hoja
        uint8_t* parts = *(uint8_t**)(node + 4);
        const char* name = parts ? SafeStr(*(char**)parts) : "?";
        if (*filter && !strstr(name, filter)) continue;
        Log("anim %d (padre %d): %s", i, *(uint16_t*)(node + 2), name);
        ++shown;
    }
}

struct CmdDef {
    const char* name;
    void (*fn)();
};
const CmdDef kCmds[] = {
    {"coophost", Cmd_CoopHost}, {"coopjoin", Cmd_CoopJoin}, {"coopinfo", Cmd_CoopInfo}, {"coopbring", Cmd_CoopBring},
    {"coopdobj", Cmd_CoopDObj}, {"coopgod", Cmd_CoopGod},   {"cooplook", Cmd_CoopLook}, {"coopstate", Cmd_CoopState},
    {"coopbodydraw", Cmd_CoopBodyDraw}, {"coopanims", Cmd_CoopAnims}, {"coopcmd", Cmd_CoopCmd}, {"coopent", Cmd_CoopEnt},
    {"coophealth", Cmd_CoopHealth}, {"coopkill", Cmd_CoopKill}, {"cooplists", Cmd_CoopLists},
    {"coopallies", [] { LogAllies("coopallies"); }},
    {"cooprejoin", Cmd_CoopRejoin}, {"coopendlevel", Cmd_CoopEndLevel}, {"coopweapons", Cmd_CoopWeapons}, {"coopuiclick", Cmd_CoopUiClick}, {"coopnet", Cmd_CoopNet},
    {"coopjoinfriend", Cmd_CoopJoinFriend}, {"coopgive", Cmd_CoopGive}, {"coopleave", Cmd_CoopLeave},
    {"coopuses", Cmd_CoopUses}, {"coopload", Cmd_CoopLoad}, {"coopfind", Cmd_CoopFind}, {"coopuse", Cmd_CoopUse}, {"cooppickup", Cmd_CoopPickup},
};

}  // namespace

#define EXPORT extern "C" __declspec(dllexport)

EXPORT uint32_t Coop_StateVersion() { return (uint32_t)sizeof(State) ^ (STATE_VERSION << 28); }
EXPORT int Coop_StateSize() { return (int)sizeof(State); }

EXPORT void Coop_Init(const CoreApi* api, void* state, int fresh)
{
    g_api = api;
    S = (State*)state;
    if (fresh) {
        S->sock = INVALID_SOCKET;
        S->role = NONE;
    }
    WatchGameDll(true);
    Log("nucleo listo (rol %d, %s)", S->role, fresh ? "estado nuevo" : "estado conservado");
    if (!steam::SelfTest()) Log("steam: FALLA la autoprueba de direcciones falsas / nombres");
    steam::log = Log;
}

EXPORT void Coop_Shutdown()
{
    WatchGameDll(false);  // el aviso apunta a esta DLL, que se va a descargar
    HookVmCall(false);
    HookCgame(false);  // el puntero apunta a esta DLL, que se va a descargar
    HookDamage(false);
    HookSpawnServer(false);
    HookLoadGame(false);
    HookUsercmd(false);
    HookPlayerTrace(false);
    HookCompass(false);
    SkipUiPauseCheck(false);
    steam::Stop();
    Log("nucleo descargado");
    g_api = nullptr;
}

EXPORT const char* Coop_Commands()
{
    static char list[512];  // nombres de los comandos separados por espacios
    if (!list[0])
        for (const CmdDef& c : kCmds) {
            strcat(list, c.name);
            strcat(list, " ");
        }
    return list;
}

EXPORT void Coop_Command(const char* name)
{
    for (const CmdDef& c : kCmds)
        if (!_stricmp(c.name, name)) return c.fn();
}

// ---------- ganchos (los llama ddraw.dll) ----------

EXPORT void __cdecl Coop_SendPacket(int sock, const void* data, int len, const netadr_t* to)
{
    if (S->sock != INVALID_SOCKET) SendTo(ToSock(*to), data, len);
}

// Se llama cuando la cola loopback de `sock` esta vacia: devuelve paquetes UDP del motor y
// procesa los de control.
EXPORT int __cdecl Coop_GetPacket(int sock, msg_t* msg, netadr_t* from)
{
    PollCmdFile();
    StatsTick();
    SteamFrame();
    if (S->role == HOST) HostLobbyTick();
    UiPausedFrame();
    if (S->sock == INVALID_SOCKET) {  // sin coop: los jugadores guardados de una partida coop se van enseguida
        if (sock == NS_SERVER) HostDropGhosts(0);
        return 0;
    }
    FlushDelayed();
    if (S->role == HOST && sock == NS_SERVER) {  // corre aunque el juego este en pausa
        HostCheckReload();
        HostNoPause();
    }
    if (!((S->role == HOST && sock == NS_SERVER) || (S->role == JOINER && sock == NS_CLIENT))) return 0;
    if (S->role == JOINER && !S->joined && GetTickCount() - S->lastJoinTry > 1000) JoinerSendJoin();
    if (S->role == JOINER && !S->joined && g_lobbyUi && GetTickCount() - g_hostSeen > 10000) {
        // en el lobby y el host no manda nada (se cerro o se corto): sin la lista vieja; se sigue intentando
        ClearLobbyUi();
        Log("lobby: el host no contesta");
        CoopStatus("No answer from the host. Still trying to join...");
    }

    static uint8_t buf[0x10000];
    for (;;) {
        sockaddr_in a;
        int alen = sizeof a;
        int n = recvfrom(S->sock, (char*)buf, sizeof buf, 0, (sockaddr*)&a, &alen);
        if (n <= 0) {  // UDP vacio: lo que llego por Steam
            uint64_t id;
            if ((n = steam::Recv(buf, sizeof buf, &id)) > 0) a = steam::Addr(S->steamPeer, id);
        }
        if (n <= 0) {
            if (S->role == HOST) HostCheckRemotes();
            return 0;
        }
        if (S->role == HOST) {
            int slot = FindSlot(a);
            if (slot > 0) g_lastSeen[slot] = GetTickCount();
        } else if (a.sin_addr.s_addr == S->host.sin_addr.s_addr && a.sin_port == S->host.sin_port) {
            g_hostSeen = GetTickCount();
        }
        if (n >= 5 && *(uint32_t*)buf == CTRL) {
            ++g_statCtrl;
            Reader r{buf + 5, buf + n};
            if (S->role == HOST && buf[4] == M_JOIN) HostJoin(a, r);
            else if (S->role == HOST && buf[4] == M_BYE && FindSlot(a) > 0) HostDropRemote(FindSlot(a));
            else if (S->role == HOST && buf[4] == M_BYE) g_lobby.Remove(a), g_lobbyDirty = true;  // se fue del lobby
            else if (S->role == JOINER) JoinerControl(buf[4], r);
            continue;
        }
        if (n > msg->maxsize) continue;
        if (S->role == JOINER && !S->joined) continue;
        memcpy(msg->data, buf, n);
        msg->cursize = n;
        *from = ToNet(a);
        ++g_statRecv;
        return 1;
    }
}

// Despues de SV_SendClientMessages (que solo atiende al slot 0): snapshots + estados a los remotos.
EXPORT void __cdecl Coop_HostFrame()
{
    if (S->role != HOST) return;
    HookCgame(true);
    HookDamage(true);
    HookSpawnServer(true);
    HookLoadGame(true);
    HookUsercmd(true);
    HookPlayerTrace(true);
    PlayersNotSolidForPrediction();
    static int lastTime;
    int now = g::sv_time;
    float dt = (now - lastTime) / 1000.0f;
    lastTime = now;
    if (dt < 0 || dt > 0.2f) dt = 0;
    HostUpdateBodies();
    // solo en los frames del servidor, como el motor con la IA: entre uno y otro el cgame avanza el lado cliente de
    // cada DObj del snapshot (trap 147); copiarlo del servidor en cada frame lo dejaba a 20 cuadros por segundo
    if (dt > 0) HostAnimateBodies(dt);
    HostDownedFrame(dt);
    HostVehicles();
    HostHideRiders();
    HostTurretUsers();
    HostUseGive();
    if (CoopActive()) HostCatchUp(dt);
    uint8_t team = 0;  // quien esta en el mapa y donde (brujula de todos)
    float teamPos[g::MAX_CLIENTS][3] = {};
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (!PlayerInGame(n)) continue;
        team |= 1 << n;
        memcpy(teamPos[n], PlayerState(n) + 0x14, 8);
        teamPos[n][2] = *(float*)(g::Entity(n) + 0x48);  // apos.trBase yaw
    }
    if (CoopActive()) DrawTeamOnCompass(team, teamPos, 0);
    for (int n = 0; n < g::MAX_CLIENTS; ++n) {
        if (!S->god[n] || !g::sv_gameClients || *(int*)(g::Client(n) + g::CL_STATE) != 1) continue;
        uint8_t* ps = g::PlayerState(n);
        *(int*)(ps + g::PS_HEALTH) = *(int*)(ps + g::PS_MAXHEALTH);              // ps.stats vida = maxima
        *(int*)(g::Entity(n) + g::GE_HEALTH) = *(int*)(ps + g::PS_MAXHEALTH);    // ent->health (ver ClientSpawn)
    }
    for (int n = 1; n < g::MAX_CLIENTS; ++n) {
        if (!S->remote[n].active) continue;
        uint8_t* cl = g::Client(n);
        if (*(int*)(cl + g::CL_STATE) != 1) { S->remote[n].active = false; continue; }
        FixClientNum(n);
        GiveHostLoadout(n);
        CopyHostViewmodel(n);
        g::SV_SendClientSnapshot(cl);
        ++g_statSnaps;
        Writer w(M_DOWNED);  // quien esta caido (el remoto filtra su prediccion y avisa) y la brujula
        uint8_t mask = 0;
        for (int m = 0; m < g::MAX_CLIENTS; ++m) mask |= S->downed[m] << m;
        w.Put<uint8_t>(mask);
        w.Put<uint8_t>(team);
        w.Put(teamPos, sizeof teamPos);
        // cg_hudcompassvisible del host: los scripts la cambian con setcvar, que solo llega al host. bomber la apaga (tiene
        // su propia brujula) y el remoto veia dos (issue #21)
        uint8_t* compass = g::Cvar_FindVar("cg_hudcompassvisible");
        w.Put<uint8_t>(!compass || *(int*)(compass + 0x20) != 0);
        SendTo(S->remote[n].addr, w.buf, w.len);
        SendEntities(n);
        SendDObjs(n);
    }
}

// En el que se une el servidor local no corre, pero el cliente del SP toma su reloj de sv.time
// (CL_Frame 0x40df80): lo avanzamos siguiendo al ultimo snapshot del host, un snapshot atras para interpolar.
EXPORT int __cdecl Coop_FrozenFrame(int msec)
{
    if (!S->frozen) return 0;
    HookCgame(true);
    HookUsercmd(true);
    HookVmCall(true);
    JoinerSkipPregame();
    JoinerKeepAlive();
    if (!S->frozen) return 0;  // se perdio el host
    DrawTeamOnCompass(g_team, g_teamPos, S->slot);
    int& t = S->frozenTime;
    int latest = g::cl_snapServerTime, before = t;
    int target = latest - 50;
    t += msec;
    if (t < target - 300) t = target;  // al entrar o tras un corte: salto
    else if (t > latest) t = latest;   // nunca adelante del ultimo snapshot
    else if (t < target - 10) t += 1;  // se acerca de a poco
    g::sv_time = t;
    // sin esto quedaba en 0 (SV_Frame no corre) y el cliente no avanzaba las animaciones entre los M_ANIM del host:
    // soldados y jugadores se movian a 20 cuadros por segundo
    g::sv_animFrametime = t > before && t - before < 300 ? t - before : 0;
    g::Com_SyncClientDObjs();           // lo hace un trap del juego, que aca no corre
    return 1;
}
