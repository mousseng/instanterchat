// instanterchat: battle messages in the chat log as soon as their action packet arrives, instead of
// when the action's animation gets to them. The floating damage numbers keep the animation's time.
//
// How the client does it (FFXiMain RVAs):
//
// A 0x028's results go in a refcounted holder that the acting entity's scheduler keeps at +0x90:
//   holder +0x0 u16 references, +0x8 u16 results printed, +0xA u16 last printed, +0xC results list
//   list   +0x1C s16 result count, +0x20 0x34-byte results (+0x18 message), +0x24 u8 printed[64]
// Scheduler opcode 0x2B prints the next result (18C810), opcode 0x71 prints part 1 or 2 of the
// last one (18C870), and a holder prints whatever is left as its last reference goes (18C620).
// Each print is 09E090(holder, result, part), part 0 the message, 1 the additional effect, 2 the
// spikes; it spawns the floating number (056C70, unless the jne at 9E229 skips it) and then queues
// the chat line (AD660, called at 9E35D), together.
//
// What this does: holders are caught as they are attached to a scheduler (057CC0) and kept with a
// reference of our own. At the end of the frame, once the 0x028 handler has filled them in, every
// part of every result goes through 09E090 with the floating number skipped, so only the chat line
// comes out. The scheduler's own prints then run as they always did, but for results already let
// out the chat line is dropped, so only the floating number comes out, on the animation's time.
//
// Scheduler opcode 0x80 clones the holder (18CEF0: new holder and list, results copied, then all
// marked printed by 05E380) and hands the clone to another entity's effect (A8E30); its own 0x71
// prints are how a skillchain's line comes out. A clone takes its source's results let out, and
// any let out later. Clones are mostly freed by 18C620 without a release we see, so a holder is
// known by its list (+0xC) as well, its address and the list's being taken again only together.
// Every change to the client is the target of a call it already makes, or one branch made a jmp for
// the length of our own calls; each is checked before it is made.

#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "Ashita.h"

#define CHAT_HEADER "\x1e\x51[\x1e\x06instanterchat\x1e\x51]\x1e\x01 "

// Everything is found by signature in FFXiMain's .text, each having to match exactly once ('|'
// marks the address wanted when the signature starts before it). RVAs are of the 2026-10-24 and
// 2026-12-01 builds (where they differ); signatures were made by tools/sigtool.py. The functions are
// the targets of the calls found, and have to agree: both prints call one format, both releases
// one release, and the chat call and floating branch lie inside that format.
#define SIG_ATTACH_SITE   "E8 ?? ?? ?? ?? 8B 54 24 14 8B 4C 24 18 3B CB"           // 057400: call 057CC0, scheduler::AttachHolder(holder), in scheduler start
#define SIG_FORMAT_SITE1  "E8 ?? ?? ?? ?? 66 8B 47 08 8B 4F 0C"                    // 18C84C/18DE1C: call 09E090 (cdecl (holder, result, part)) in opcode 0x2B's print, and the last release's
#define SIG_FORMAT_SITE2  "52 51 | E8 ?? ?? ?? ?? 83 C4 0C C2 04 00"               // 18C87D/18DE4D: call 09E090 in opcode 0x71's print
#define SIG_RELEASE_SITE1 "E8 ?? ?? ?? ?? 8B 8E 80 00 00 00 8B 09"                 // 057537: call 18CEA0/18E470, holder::Release(), as a scheduler is torn down
#define SIG_RELEASE_SITE2 "E8 ?? ?? ?? ?? 8B CB E8 ?? ?? ?? ?? F6 44 24 0C 01"     // 0A9684
#define SIG_CLONE_SITE    "E8 ?? ?? ?? ?? 8B F8 8B CF E8 ?? ?? ?? ?? 57"           // 05BAD3: call 18CEF0/18E4C0, holder::Clone(), scheduler opcode 0x80
#define SIG_CHAT_SITE     "E8 ?? ?? ?? ?? 83 C4 1C 5F 5E 5D 5B 83 C4 20"           // 09E35D: call AD660 in 09E090: the chat line
#define SIG_FLOAT_BRANCH  "0F 85 ?? ?? ?? ?? 8B CE E8 ?? ?? ?? ?? 85 C0 0F 84 ?? ?? ?? ?? 57" // 09E229: jne 9E328, skips the floating number when taken
#define SIG_GAME_STATE    "A1 ?? ?? ?? ?? 83 38 60" // mov eax, [state]; cmp [eax], 0x60: many, all naming 456A28/457BD8
#define FORMAT_SIZE 0x2E0 // 09E090 runs to 09E36C
#define HOLDERS_MAX 256
#define RESULTS_MAX 64

typedef void(__thiscall* AttachFn)(void* scheduler, void* holder);
typedef void(__thiscall* ReleaseFn)(void* holder);
typedef void*(__thiscall* CloneFn)(void* holder);
typedef void(__cdecl* FormatFn)(void* holder, int result, int part);
typedef void(__cdecl* ChatFn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static AttachFn GameAttach;
static ReleaseFn GameRelease;
static CloneFn GameClone;
static FormatFn GameFormat;
static ChatFn GameChat;
static void** GameState;
static bool DropChat; // set around the scheduler's prints of results already let out

class InstanterChat;
static InstanterChat* Instance;

static void __fastcall AttachHook(void* scheduler, void* edx, void* holder);
static void __fastcall ReleaseHook(void* holder, void* edx);
static void* __fastcall CloneHook(void* holder, void* edx);
static void __cdecl FormatHook(void* holder, int result, int part);
static void __cdecl ChatHook(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g)
{
    if (!DropChat)
        GameChat(a, b, c, d, e, f, g);
}

// Points the call at site (which must be a call to expect) at to
static bool PatchCall(uintptr_t site, uintptr_t expect, uintptr_t to)
{
    uint8_t* call = (uint8_t*)site;
    if (call[0] != 0xE8 || site + 5 + *(int32_t*)(call + 1) != expect)
        return false;
    DWORD old;
    VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old);
    *(int32_t*)(call + 1) = (int32_t)(to - (site + 5));
    VirtualProtect(call + 1, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    return true;
}

// Each match of a signature ("8B ?? | E8", see above) in [start, end), up to max, as the address at
// its '|'; returns how many there were, counting past max
static uint32_t Scan(uintptr_t start, uintptr_t end, const char* sig, uintptr_t* found, uint32_t max)
{
    int16_t bytes[64]; // -1 wild
    uint32_t len = 0, lead = 0;
    for (const char* s = sig; *s && len < 64;) {
        if (*s == ' ') {
            ++s;
        } else if (*s == '|') {
            lead = len;
            ++s;
        } else if (*s == '?') {
            bytes[len++] = -1;
            s += 2;
        } else {
            const char hex[3] = { s[0], s[1], 0 };
            bytes[len++] = (int16_t)strtoul(hex, nullptr, 16);
            s += 2;
        }
    }
    uint32_t count = 0;
    for (uintptr_t a = start; a + len <= end; ++a) {
        const uint8_t* p = (const uint8_t*)a;
        uint32_t i = 0;
        while (i < len && (bytes[i] < 0 || p[i] == bytes[i]))
            ++i;
        if (i == len) {
            if (count < max)
                found[count] = a + lead;
            ++count;
        }
    }
    return count;
}

static uintptr_t CallTarget(uintptr_t site) { return site + 5 + *(const int32_t*)(site + 1); }

// Makes the jne that skips the floating number a jmp (nop; jmp rel32, same target), or puts it back
static uintptr_t FloatBranch;
static void SkipFloating(bool skip)
{
    uint8_t* branch = (uint8_t*)FloatBranch;
    DWORD old;
    VirtualProtect(branch, 2, PAGE_EXECUTE_READWRITE, &old);
    branch[0] = skip ? 0x90 : 0x0F;
    branch[1] = skip ? 0xE9 : 0x85;
    VirtualProtect(branch, 2, old, &old);
    FlushInstructionCache(GetCurrentProcess(), branch, 2);
}

// The calls made ours: site and game are filled in by Find
struct Site {
    const char* name;
    const char* sig;
    uintptr_t hook;
    uintptr_t site, game;
};
static Site Sites[] = {
    { "attach", SIG_ATTACH_SITE, (uintptr_t)AttachHook, 0, 0 },
    { "format 0x2B", SIG_FORMAT_SITE1, (uintptr_t)FormatHook, 0, 0 },
    { "format 0x71", SIG_FORMAT_SITE2, (uintptr_t)FormatHook, 0, 0 },
    { "release teardown", SIG_RELEASE_SITE1, (uintptr_t)ReleaseHook, 0, 0 },
    { "release A9684", SIG_RELEASE_SITE2, (uintptr_t)ReleaseHook, 0, 0 },
    { "clone", SIG_CLONE_SITE, (uintptr_t)CloneHook, 0, 0 },
    { "chat", SIG_CHAT_SITE, (uintptr_t)ChatHook, 0, 0 },
};
#define SITES (int)(sizeof(Sites) / sizeof(Sites[0]))
enum { S_ATTACH, S_FORMAT1, S_FORMAT2, S_RELEASE1, S_RELEASE2, S_CLONE, S_CHAT };

class InstanterChat : public IPlugin {
    IAshitaCore* m_Core = nullptr;
    uintptr_t m_Base = 0;
    bool m_Hooked = false;  // the calls are ours, from load to unload
    bool m_Enabled = true;  // new actions are let out early; off leaves them to the scheduler
    char m_Problem[160] = "";  // why not hooked

    // Holders waiting for the end of the frame, each with a reference of ours, and the results of
    // each holder already let out, whose chat lines the scheduler's prints are to drop
    void* m_Pending[HOLDERS_MAX];
    uint32_t m_PendingCount = 0;
    struct Released {
        void* holder;
        void* list;
        void* source; // the holder a clone was made from, whose results let out later are the clone's too
        void* sourceList;
        uint64_t results;
    };
    Released m_Released[HOLDERS_MAX] = {};
    uint32_t m_ReleasedNext = 0;
    uint32_t m_LetOut = 0, m_Dropped = 0;

    void Print(const char* format, ...)
    {
        char line[512];
        va_list args;
        va_start(args, format);
        vsnprintf(line, sizeof(line), format, args);
        va_end(args);
        m_Core->GetChatManager()->Writef(0, false, "%s%s", CHAT_HEADER, line);
    }

    static uint16_t& Refs(void* holder) { return *(uint16_t*)holder; }
    static void* List(void* holder) { return *(void**)((uint8_t*)holder + 0xC); }

    Released* FindReleased(void* holder)
    {
        void* list = List(holder);
        if (!list)
            return nullptr;
        for (uint32_t i = 0; i < HOLDERS_MAX; ++i)
            if (m_Released[i].holder == holder && m_Released[i].list == list)
                return &m_Released[i];
        return nullptr;
    }

    Released* AddReleased(void* holder, uint64_t results, void* source)
    {
        Released* r = &m_Released[m_ReleasedNext];
        *r = { holder, List(holder), source, source ? List(source) : nullptr, results };
        m_ReleasedNext = (m_ReleasedNext + 1) % HOLDERS_MAX;
        return r;
    }

    // Results of a holder let out now are let out for its clones (and theirs) too
    void PassToClones(void* holder, uint64_t results)
    {
        void* list = List(holder);
        for (uint32_t i = 0; i < HOLDERS_MAX; ++i) {
            Released& r = m_Released[i];
            if (r.holder && r.source == holder && r.sourceList == list && (r.results | results) != r.results) {
                r.results |= results;
                PassToClones(r.holder, results);
            }
        }
    }

    // Lets out the chat lines of each pending holder whose scheduler still has it, and lets go of
    // our reference. A result whose message is still 0 is left to the scheduler, and so is a holder
    // whose scheduler has already gone: letting go of it prints everything, as it always did.
    void ReleasePending()
    {
        if (!m_PendingCount)
            return;
        if (!*GameState || *(uint32_t*)*GameState != 0x60)
            return; // not in game: 09E090 would print nothing, so wait
        for (uint32_t h = 0; h < m_PendingCount; ++h) {
            uint8_t* holder = (uint8_t*)m_Pending[h];
            uint8_t* list = *(uint8_t**)(holder + 0xC);
            Released* known = FindReleased(holder); // let out in an earlier frame, by another attach
            const uint64_t before = known ? known->results : 0;
            uint64_t results = 0;
            if (list && Refs(holder) > 1) {
                int count = *(int16_t*)(list + 0x1C);
                if (count > RESULTS_MAX)
                    count = RESULTS_MAX;
                const uint8_t* entries = *(uint8_t**)(list + 0x20);
                SkipFloating(true);
                for (int i = 0; i < count && entries; ++i) {
                    if (list[0x24 + i] || ((before >> i) & 1) || !*(const uint32_t*)(entries + i * 0x34 + 0x18))
                        continue; // printed already, let out already, or not filled in
                    for (int part = 0; part < 3; ++part)
                        GameFormat(holder, i, part);
                    results |= 1ull << i;
                    ++m_LetOut;
                }
                SkipFloating(false);
            }
            if (results && known)
                known->results |= results;
            else if (results)
                AddReleased(holder, results, nullptr);
            if (results)
                PassToClones(holder, results);
            OnRelease(holder);
        }
        m_PendingCount = 0;
    }

    // Finds every call, branch and pointer by signature (see the top), or says what was not found
    bool Find()
    {
        auto nt = (const IMAGE_NT_HEADERS*)(m_Base + ((const IMAGE_DOS_HEADER*)m_Base)->e_lfanew);
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        uintptr_t start = 0, end = 0;
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
            if (!memcmp(section->Name, ".text", 6)) {
                start = m_Base + section->VirtualAddress;
                end = start + section->Misc.VirtualSize;
            }
        if (!start) {
            snprintf(m_Problem, sizeof(m_Problem), "no .text in FFXiMain.dll");
            return false;
        }
        for (int i = 0; i < SITES; ++i) {
            uintptr_t found = 0;
            const uint32_t count = Scan(start, end, Sites[i].sig, &found, 1);
            if (count != 1) {
                snprintf(m_Problem, sizeof(m_Problem), "the %s call matched %u times, not once", Sites[i].name, count);
                return false;
            }
            Sites[i].site = found;
            Sites[i].game = CallTarget(found);
        }
        uintptr_t branch = 0;
        uint32_t count = Scan(start, end, SIG_FLOAT_BRANCH, &branch, 1);
        if (count != 1) {
            snprintf(m_Problem, sizeof(m_Problem), "the floating number branch matched %u times, not once", count);
            return false;
        }
        const uintptr_t format = Sites[S_FORMAT1].game;
        if (Sites[S_FORMAT2].game != format || Sites[S_RELEASE2].game != Sites[S_RELEASE1].game ||
            Sites[S_CHAT].site <= format || Sites[S_CHAT].site >= format + FORMAT_SIZE ||
            branch <= format || branch >= Sites[S_CHAT].site) {
            snprintf(m_Problem, sizeof(m_Problem), "the calls found do not agree on format and release");
            return false;
        }
        // the state pointer: every read of it in .text that names a pointer in this module, all one
        uintptr_t reads[64];
        count = Scan(start, end, SIG_GAME_STATE, reads, 64);
        uintptr_t state = 0;
        uint32_t agree = 0;
        for (uint32_t i = 0; i < count && i < 64; ++i) {
            const uintptr_t p = *(const uint32_t*)(reads[i] + 1);
            if (p < m_Base || p >= m_Base + nt->OptionalHeader.SizeOfImage)
                continue;
            if (state && p != state) {
                snprintf(m_Problem, sizeof(m_Problem), "the game state reads name %08X and %08X", (uint32_t)state, (uint32_t)p);
                return false;
            }
            state = p;
            ++agree;
        }
        if (agree < 2) {
            snprintf(m_Problem, sizeof(m_Problem), "the game state pointer was read %u times, not 2 or more", agree);
            return false;
        }
        FloatBranch = branch;
        GameState = (void**)state;
        GameAttach = (AttachFn)Sites[S_ATTACH].game;
        GameFormat = (FormatFn)format;
        GameRelease = (ReleaseFn)Sites[S_RELEASE1].game;
        GameClone = (CloneFn)Sites[S_CLONE].game;
        GameChat = (ChatFn)Sites[S_CHAT].game;
        return true;
    }

    // Points every call at our hooks, or back at the client, putting back what was done if one of
    // them is not the call it should be
    bool Hook(bool on)
    {
        if (on == m_Hooked)
            return true;
        const uint8_t* branch = (const uint8_t*)FloatBranch;
        if (on && (branch[0] != 0x0F || branch[1] != 0x85)) {
            snprintf(m_Problem, sizeof(m_Problem), "the floating number branch is not a jne (patched by something else?)");
            return false;
        }
        if (!on) {
            for (uint32_t h = 0; h < m_PendingCount; ++h)
                OnRelease(m_Pending[h]);
            m_PendingCount = 0;
        }
        for (int i = 0; i < SITES; ++i) {
            const bool done = on ? PatchCall(Sites[i].site, Sites[i].game, Sites[i].hook)
                                 : PatchCall(Sites[i].site, Sites[i].hook, Sites[i].game);
            if (!done) {
                for (int j = 0; j < i; ++j)
                    PatchCall(Sites[j].site, on ? Sites[j].hook : Sites[j].game, on ? Sites[j].game : Sites[j].hook);
                snprintf(m_Problem, sizeof(m_Problem), "the %s call is not the call it was (patched by something else?)", Sites[i].name);
                return false;
            }
        }
        m_Hooked = on;
        return true;
    }

public:
    const char* GetName() const override { return "instanterchat"; }
    const char* GetAuthor() const override { return "lin"; }
    const char* GetDescription() const override { return "Battle messages in the chat log when their packet arrives, not at the animation's hit."; }
    const char* GetLink() const override { return ""; }
    double GetVersion() const override { return 1.2; }
    uint32_t GetFlags() const override
    {
        return (uint32_t)(Ashita::PluginFlags::UseCommands | Ashita::PluginFlags::UseDirect3D);
    }

    bool Initialize(IAshitaCore* core, ILogManager*, uint32_t) override
    {
        m_Core = core;
        Instance = this;
        m_Base = (uintptr_t)GetModuleHandleA("FFXiMain.dll");
        if (!m_Base)
            return false;
        if (!Find() || !Hook(true))
            Print("not active, nothing changed: %s", m_Problem);
        return true;
    }

    void Release() override
    {
        Hook(false);
        Instance = nullptr;
    }

    // Direct3D is only for Present; the SDK's default here returns false, which fails the load
    bool Direct3DInitialize(IDirect3DDevice8*) override { return true; }

    void Direct3DPresent(const RECT*, const RECT*, HWND, const RGNDATA*) override
    {
        if (m_Hooked)
            ReleasePending();
    }

    bool HandleCommand(int32_t, const char* command, bool) override
    {
        if (_strnicmp(command, "/instanterchat", 14) != 0 || (command[14] && command[14] != ' '))
            return false;
        const char* args = command + 14;
        while (*args == ' ')
            ++args;
        if (!_stricmp(args, "on") || !_stricmp(args, "off"))
            m_Enabled = !_stricmp(args, "on");
        if (!m_Hooked)
            Print("not active: %s", m_Problem);
        else
            Print("%s; %u results let out early, %u later chat lines dropped. /instanterchat on | off",
                  m_Enabled ? "on" : "off", m_LetOut, m_Dropped);
        return true;
    }

    void OnAttach(void* scheduler, void* holder)
    {
        GameAttach(scheduler, holder);
        if (!m_Enabled || !holder || m_PendingCount == HOLDERS_MAX)
            return; // the last left to the scheduler
        // one action can attach its holder to several schedulers: it is let out once
        for (uint32_t h = 0; h < m_PendingCount; ++h)
            if (m_Pending[h] == holder)
                return;
        ++Refs(holder);
        m_Pending[m_PendingCount++] = holder;
    }

    // The scheduler's print of one part of one result: its chat line is dropped if already let out
    void OnFormat(void* holder, int result, int part)
    {
        const Released* r = FindReleased(holder);
        const bool drop = r && result >= 0 && result < RESULTS_MAX && ((r->results >> result) & 1);
        if (drop)
            ++m_Dropped;
        DropChat = drop;
        GameFormat(holder, result, part);
        DropChat = false;
    }

    // Forgets a holder once it is freed, and its address free to be used again: after the client's
    // release, since the last one prints what is left (18C620), and those chat lines are to be dropped
    void OnRelease(void* holder)
    {
        const bool last = Refs(holder) == 1;
        Released* r = last ? FindReleased(holder) : nullptr; // found while the list is still there
        GameRelease(holder);
        if (r)
            r->holder = nullptr;
    }

    // A clone's scheduler prints are dropped for what its source has let out
    void* OnClone(void* holder)
    {
        void* clone = GameClone(holder);
        if (clone && List(clone)) {
            const Released* r = FindReleased(holder);
            AddReleased(clone, r ? r->results : 0, holder);
        }
        return clone;
    }
};

static void __fastcall AttachHook(void* scheduler, void*, void* holder) { Instance->OnAttach(scheduler, holder); }
static void __fastcall ReleaseHook(void* holder, void*) { Instance->OnRelease(holder); }
static void* __fastcall CloneHook(void* holder, void*) { return Instance->OnClone(holder); }
static void __cdecl FormatHook(void* holder, int result, int part) { Instance->OnFormat(holder, result, part); }

extern "C" {
    IPlugin* __stdcall expCreatePlugin(const char*) { return new InstanterChat(); }
    void __stdcall expDestroyPlugin(void* instance) { delete (InstanterChat*)instance; }
    double __stdcall expGetInterfaceVersion() { return ASHITA_INTERFACE_VERSION; }
}
