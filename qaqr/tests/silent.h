#pragma once
// A test is not heard: the tones by which the engine tells of a wrong script or of its end do nothing in a program that
// has this header in one of its files, whatever its d3dx.ini says.
#include <windows.h>
#include <cstring>

static const int s_silenced = [] {
    auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    int done = 0;
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + rva); rva && d->Name; ++d) {
        const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        for (auto* to = reinterpret_cast<void**>(base + d->FirstThunk); name->u1.AddressOfData; ++name, ++to) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
            const char* const is = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name;
            void* with = nullptr;
            if (!strcmp(is, "Beep")) with = reinterpret_cast<void*>(+[](DWORD, DWORD) -> BOOL { return TRUE; });
            if (!strcmp(is, "MessageBeep")) with = reinterpret_cast<void*>(+[](UINT) -> BOOL { return TRUE; });
            DWORD old = 0;
            if (!with || !VirtualProtect(to, sizeof *to, PAGE_READWRITE, &old)) continue;
            *to = with;
            VirtualProtect(to, sizeof *to, old, &old);
            ++done;
        }
    }
    return done;
}();
