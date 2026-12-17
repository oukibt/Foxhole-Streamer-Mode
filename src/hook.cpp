#include "hook.h"
#include <stdlib.h>
#include <string.h>

namespace HookEngine
{

    struct DecodedInst
    {
        uint8_t len;
        uint8_t opcode;
        uint8_t opcode2;
        bool isRipRelative;
        uint8_t dispOffset;
        int32_t disp32;
        int32_t relImm;
        bool error;
    };

    static bool HasModRM1(uint8_t op)
    {
        if ((op & 0xC7) == 0x04 || (op & 0xC7) == 0x05)
            return false;
        if (op >= 0x50 && op <= 0x5F)
            return false;
        if (op == 0x68 || op == 0x6A || (op >= 0x6C && op <= 0x6F))
            return false;
        if (op >= 0x70 && op <= 0x7F)
            return false;
        if (op >= 0x90 && op <= 0xBF)
            return false;
        if (op == 0xC2 || op == 0xC3 || (op >= 0xC8 && op <= 0xCD) || op == 0xCF)
            return false;
        if (op >= 0xD4 && op <= 0xD7)
            return false;
        if (op >= 0xE0 && op <= 0xEF)
            return false;
        if (op == 0xF1 || op == 0xF4 || op == 0xF5 || (op >= 0xF8 && op <= 0xFD))
            return false;

        return true;
    }

    static bool HasModRM2(uint8_t op2)
    {
        if ((op2 >= 0x05 && op2 <= 0x09) || op2 == 0x0B || op2 == 0x0E)
            return false;
        if ((op2 >= 0x30 && op2 <= 0x35) || op2 == 0x37 || op2 == 0x77)
            return false;
        if (op2 >= 0x80 && op2 <= 0x8F)
            return false;
        if (op2 == 0xA0 || op2 == 0xA1 || op2 == 0xA2 || op2 == 0xA8 || op2 == 0xA9 || op2 == 0xAA)
            return false;
        if (op2 >= 0xC8 && op2 <= 0xCF)
            return false;

        return true;
    }

    static DecodedInst DecodeInst64(const uint8_t *code)
    {
        DecodedInst out = {};
        const uint8_t *p = code;
        bool p66 = false, p67 = false, pF2 = false, rexW = false;

        for (int i = 0; i < 14; ++i)
        {
            uint8_t c = *p;
            if (c == 0xF2)
            {
                pF2 = true;
                ++p;
            }
            else if (c == 0xF3 || c == 0xF0 || c == 0x26 || c == 0x2E ||
                     c == 0x36 || c == 0x3E || c == 0x64 || c == 0x65)
            {
                ++p;
            }
            else if (c == 0x66)
            {
                p66 = true;
                ++p;
            }
            else if (c == 0x67)
            {
                p67 = true;
                ++p;
            }
            else break;
        }

        if ((*p & 0xF0) == 0x40)
        {
            rexW = ((*p++ >> 3) & 1) != 0;
        }

        uint8_t op = *p++;
        out.opcode = op;
        bool is2B = false, is38 = false, is3A = false;
        uint8_t op2 = 0, modrmReg = 0;

        if (op == 0x0F)
        {
            is2B = true;
            op2 = *p++;
            out.opcode2 = op2;
            if (op2 == 0x38)
            {
                is38 = true;
                ++p;
            }
            else if (op2 == 0x3A)
            {
                is3A = true;
                ++p;
            }
        }

        const bool hasModRM = (is38 || is3A) ? true : (is2B ? HasModRM2(op2) : HasModRM1(op));
        if (hasModRM)
        {
            uint8_t modrm = *p++;
            uint8_t mod = (modrm >> 6) & 3;
            uint8_t rm = modrm & 7;
            modrmReg = (modrm >> 3) & 7;

            int dispSize = 0;
            if (mod != 3)
            {
                if (rm == 4)
                {
                    uint8_t sib = *p++;
                    if ((sib & 7) == 5 && mod == 0) dispSize = 4;
                }
                if (mod == 0 && rm == 5)
                {
                    dispSize = 4;
                    out.isRipRelative = true;
                }
                else if (mod == 1)
                {
                    dispSize = 1;
                }
                else if (mod == 2)
                {
                    dispSize = 4;
                }
            }
            if (dispSize == 1)
            {
                ++p;
            }
            else if (dispSize == 4)
            {
                out.dispOffset = static_cast<uint8_t>(p - code);
                memcpy(&out.disp32, p, 4);
                p += 4;
            }
        }

        if (is3A)
        {
            ++p;
        }
        else if (is2B && !is38)
        {
            if (op2 >= 0x80 && op2 <= 0x8F)
            {
                memcpy(&out.relImm, p, 4);
                p += 4;
            }
            else if ((op2 >= 0x70 && op2 <= 0x73) || op2 == 0xA4 || op2 == 0xAC || op2 == 0xBA ||
                     op2 == 0xC2 || (op2 >= 0xC4 && op2 <= 0xC6) || op2 == 0x0F)
            {
                ++p;
            }
            else if (op2 == 0x78 && (p66 || pF2))
            {
                p += 2;
            }
        }
        else if (!is2B)
        {
            if ((op & 0xC7) == 0x04 || op == 0x6A || op == 0x6B || op == 0x80 || op == 0x82 || op == 0x83 ||
                op == 0xA8 || (op >= 0xB0 && op <= 0xB7) || op == 0xC0 || op == 0xC1 || op == 0xC6 ||
                op == 0xCD || op == 0xD4 || op == 0xD5 || (op >= 0xE4 && op <= 0xE7) ||
                (op == 0xF6 && modrmReg <= 1))
            {
                ++p;
            }
            else if ((op >= 0x70 && op <= 0x7F) || (op >= 0xE0 && op <= 0xE3) || op == 0xEB)
            {
                out.relImm = static_cast<int8_t>(*p++);
            }
            else if (op == 0xC2 || op == 0xCA)
            {
                p += 2;
            }
            else if (op == 0xC8)
            {
                p += 3;
            }
            else if (op == 0xE8 || op == 0xE9)
            {
                memcpy(&out.relImm, p, 4);
                p += 4;
            }
            else if (op >= 0xA0 && op <= 0xA3)
            {
                p += p67 ? 4 : 8;
            }
            else if (op >= 0xB8 && op <= 0xBF)
            {
                p += rexW ? 8 : (p66 ? 2 : 4);
            }
            else if ((op & 0xC7) == 0x05 || op == 0x68 || op == 0x69 || op == 0x81 ||
                     op == 0xA9 || op == 0xC7 || (op == 0xF7 && modrmReg <= 1))
            {
                p += (p66 && !rexW) ? 2 : 4;
            }
        }

        size_t total = static_cast<size_t>(p - code);
        if (total == 0 || total > 15)
        {
            out.error = true;
            return out;
        }
        out.len = static_cast<uint8_t>(total);
        return out;
    }

    //

    struct InstalledHook
    {
        uint8_t *target;
        uint8_t origBytes[32];
        size_t patchLen;
    };

    static constexpr size_t kMaxHooks = 32;
    static InstalledHook g_Hooks[kMaxHooks] = {};
    static size_t g_HookCount = 0;
    static uint8_t *g_TrampolinePage = nullptr;
    static size_t g_TrampolineUsed = 0;
    static constexpr size_t kTrampolinePageSize = 0x10000;

    static uint8_t *AllocateNearModule(uintptr_t baseAddr, size_t size)
    {
        SYSTEM_INFO si = {};
        GetSystemInfo(&si);
        const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
        const uintptr_t maxDelta = 0x70000000ULL;

        uintptr_t minAddr = (baseAddr > maxDelta) ? (baseAddr - maxDelta) : gran;
        if (minAddr < reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress))
        {
            minAddr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
        }

        uintptr_t maxAddr = baseAddr + maxDelta;
        if (maxAddr > reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress))
        {
            maxAddr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
        }

        for (uintptr_t addr = (baseAddr & ~(gran - 1)); addr >= minAddr; addr -= gran)
        {
            MEMORY_BASIC_INFORMATION mbi = {};
            if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) break;

            if (mbi.State == MEM_FREE && mbi.RegionSize >= size)
            {
                uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1) & ~(gran - 1);
                if (cand + size <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize)
                {
                    if (void *mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                    {
                        return static_cast<uint8_t *>(mem);
                    }
                }
            }
            if (addr < gran) break;
        }

        for (uintptr_t addr = ((baseAddr + gran) & ~(gran - 1)); addr < maxAddr;)
        {
            MEMORY_BASIC_INFORMATION mbi = {};
            if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) break;

            if (mbi.State == MEM_FREE && mbi.RegionSize >= size)
            {
                uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1) & ~(gran - 1);
                if (cand + size <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize &&
                    (cand > baseAddr ? (cand - baseAddr) : (baseAddr - cand)) < maxDelta)
                {
                    if (void *mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                    {
                        return static_cast<uint8_t *>(mem);
                    }
                }
            }
            uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            if (next <= addr) break;
            addr = (next + gran - 1) & ~(gran - 1);
        }
        return nullptr;
    }

    uintptr_t PatternScanModule(HMODULE module, const char *pattern)
    {
        if (!module || !pattern) return 0;

        auto *dos = reinterpret_cast<PIMAGE_DOS_HEADER>(module);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;

        auto *nt = reinterpret_cast<PIMAGE_NT_HEADERS>(reinterpret_cast<uintptr_t>(module) + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

        static constexpr size_t kMaxPatternBytes = 256;
        int patData[kMaxPatternBytes];
        size_t patLen = 0;

        for (const char *p = pattern; *p && patLen < kMaxPatternBytes;)
        {
            while (*p == ' ' || *p == '\t')
            {
                ++p;
            }
            if (!*p) break;
            if (*p == '?')
            {
                patData[patLen++] = -1;
                ++p;
                if (*p == '?') ++p;
            }
            else
            {
                char *end = nullptr;
                long val = strtol(p, &end, 16);
                if (end == p) break;
                patData[patLen++] = static_cast<int>(val & 0xFF);
                p = end;
            }
        }

        if (patLen == 0) return 0;

        auto *sec = IMAGE_FIRST_SECTION(nt);

        for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec)
        {
            if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) || sec->Misc.VirtualSize < patLen) continue;

            const uint8_t *start = reinterpret_cast<const uint8_t *>(reinterpret_cast<uintptr_t>(module) + sec->VirtualAddress);
            const size_t limit = sec->Misc.VirtualSize - patLen;
            const int first = patData[0];

            for (size_t i = 0; i <= limit; ++i)
            {
                if (first != -1 && start[i] != static_cast<uint8_t>(first)) continue;
                bool match = true;
                for (size_t j = 1; j < patLen; ++j)
                {
                    if (patData[j] != -1 && start[i + j] != static_cast<uint8_t>(patData[j]))
                    {
                        match = false;
                        break;
                    }
                }
                if (match) return reinterpret_cast<uintptr_t>(start + i);
            }
        }
        return 0;
    }

    static void WriteAbsJump64(uint8_t *dst, uintptr_t targetAddr)
    {
        dst[0] = 0xFF;
        dst[1] = 0x25;
        *reinterpret_cast<uint32_t *>(dst + 2) = 0;
        *reinterpret_cast<uint64_t *>(dst + 6) = targetAddr;
    }

    bool InstallHook(void *targetPtr, void *detourPtr, void **outOriginal)
    {
        if (!targetPtr || !detourPtr || !outOriginal || g_HookCount >= kMaxHooks) return false;

        uint8_t *target = static_cast<uint8_t *>(targetPtr);
        if (!g_TrampolinePage)
        {
            g_TrampolinePage = AllocateNearModule(reinterpret_cast<uintptr_t>(target), kTrampolinePageSize);
            if (!g_TrampolinePage) return false;
        }
        if (g_TrampolineUsed + 128 > kTrampolinePageSize) return false;

        g_TrampolineUsed = (g_TrampolineUsed + 15) & ~size_t(15);
        uint8_t *detourStub = g_TrampolinePage + g_TrampolineUsed;
        WriteAbsJump64(detourStub, reinterpret_cast<uintptr_t>(detourPtr));

        intptr_t relToStub = reinterpret_cast<intptr_t>(detourStub) - reinterpret_cast<intptr_t>(target + 5);
        if (relToStub < INT32_MIN || relToStub > INT32_MAX) return false;

        uint8_t *trampCode = detourStub + 16;
        uint8_t *dst = trampCode;
        size_t copiedSrc = 0;

        while (copiedSrc < 5)
        {
            const uint8_t *inst = target + copiedSrc;
            DecodedInst di = DecodeInst64(inst);
            if (di.error || di.len == 0) return false;

            if (di.isRipRelative)
            {
                uintptr_t absAddr = reinterpret_cast<uintptr_t>(inst) + di.len + static_cast<intptr_t>(di.disp32);
                memcpy(dst, inst, di.len);
                intptr_t newDisp = static_cast<intptr_t>(absAddr) - reinterpret_cast<intptr_t>(dst + di.len);
                if (newDisp < INT32_MIN || newDisp > INT32_MAX) return false;
                *reinterpret_cast<int32_t *>(dst + di.dispOffset) = static_cast<int32_t>(newDisp);
                dst += di.len;
            }
            else if (di.opcode == 0xE8)
            {
                uintptr_t absCall = reinterpret_cast<uintptr_t>(inst) + di.len + static_cast<intptr_t>(di.relImm);
                dst[0] = 0xFF;
                dst[1] = 0x15;
                *reinterpret_cast<uint32_t *>(dst + 2) = 2;
                dst[6] = 0xEB;
                dst[7] = 0x08;
                *reinterpret_cast<uint64_t *>(dst + 8) = absCall;
                dst += 16;
            }
            else if (di.opcode == 0xE9 || di.opcode == 0xEB)
            {
                uintptr_t absJmp = reinterpret_cast<uintptr_t>(inst) + di.len + static_cast<intptr_t>(di.relImm);
                WriteAbsJump64(dst, absJmp);
                dst += 14;
            }
            else if ((di.opcode & 0xF0) == 0x70 || (di.opcode == 0x0F && (di.opcode2 & 0xF0) == 0x80))
            {
                uint8_t cond = (di.opcode == 0x0F) ? (di.opcode2 & 0x0F) : (di.opcode & 0x0F);
                uintptr_t absJmp = reinterpret_cast<uintptr_t>(inst) + di.len + static_cast<intptr_t>(di.relImm);
                dst[0] = static_cast<uint8_t>(0x70 | (cond ^ 1));
                dst[1] = 14;
                WriteAbsJump64(dst + 2, absJmp);
                dst += 16;
            }
            else
            {
                memcpy(dst, inst, di.len);
                dst += di.len;
            }
            copiedSrc += di.len;
        }

        WriteAbsJump64(dst, reinterpret_cast<uintptr_t>(target + copiedSrc));
        dst += 14;

        g_TrampolineUsed = static_cast<size_t>(dst - g_TrampolinePage);
        FlushInstructionCache(GetCurrentProcess(), detourStub, static_cast<SIZE_T>(dst - detourStub));

        DWORD oldProt = 0;
        if (!VirtualProtect(target, copiedSrc, PAGE_EXECUTE_READWRITE, &oldProt)) return false;

        InstalledHook rec = {};
        rec.target = target;
        rec.patchLen = copiedSrc;
        memcpy(rec.origBytes, target, copiedSrc);

        uint8_t patch[32];
        memset(patch, 0x90, copiedSrc);
        patch[0] = 0xE9;
        *reinterpret_cast<int32_t *>(patch + 1) = static_cast<int32_t>(relToStub);

        if (copiedSrc >= 8)
        {
            InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(target), *reinterpret_cast<LONG64 *>(patch));
            if (copiedSrc > 8)
            {
                memcpy(target + 8, patch + 8, copiedSrc - 8);
            }
        }
        else
        {
            uint64_t qword = *reinterpret_cast<volatile uint64_t *>(target);
            memcpy(&qword, patch, copiedSrc);
            InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(target), static_cast<LONG64>(qword));
        }

        DWORD dummy = 0;
        VirtualProtect(target, copiedSrc, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), target, copiedSrc);

        *outOriginal = trampCode;
        g_Hooks[g_HookCount++] = rec;
        return true;
    }

    void RemoveAllHooks()
    {
        while (g_HookCount > 0)
        {
            const InstalledHook &h = g_Hooks[--g_HookCount];
            DWORD oldProt = 0;
            if (VirtualProtect(h.target, h.patchLen, PAGE_EXECUTE_READWRITE, &oldProt))
            {
                memcpy(h.target, h.origBytes, h.patchLen);
                DWORD dummy = 0;
                VirtualProtect(h.target, h.patchLen, oldProt, &dummy);
                FlushInstructionCache(GetCurrentProcess(), h.target, h.patchLen);
            }
        }
    }

} // namespace HookEngine
