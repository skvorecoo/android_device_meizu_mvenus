/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#include <dlfcn.h>
#include <elf.h>
#include <link.h>

#include <cstring>

int get_force_path(char* path);

// Inspect the already relocated PLT slot in the loaded arm64 DSO.
// dlsym(RTLD_DEFAULT, ...) alone cannot tell us what this specific caller uses.
bool checkBinding(const void* module, const char* symbol, uintptr_t expected) {
    Dl_info info{};
    if (!dladdr(module, &info)) return false;
    struct Lookup {
        uintptr_t base;
        const char* symbol;
        uintptr_t expected;
        bool matches;
    } lookup{reinterpret_cast<uintptr_t>(info.dli_fbase), symbol, expected, false};
    dl_iterate_phdr([](dl_phdr_info* image, size_t, void* data) {
        auto& target = *static_cast<Lookup*>(data);
        if (image->dlpi_addr != target.base) return 0;
        const char* strings = nullptr;
        const Elf64_Sym* symbols = nullptr;
        const Elf64_Rela* slots = nullptr;
        size_t count = 0;
        for (size_t i = 0; i < image->dlpi_phnum; ++i) {
            const auto& ph = image->dlpi_phdr[i];
            if (ph.p_type != PT_DYNAMIC) continue;
            auto* dyn = reinterpret_cast<const Elf64_Dyn*>(target.base + ph.p_vaddr);
            for (; dyn->d_tag != DT_NULL; ++dyn) {
                uintptr_t address = target.base + dyn->d_un.d_ptr;
                switch (dyn->d_tag) {
                    case DT_STRTAB: strings = reinterpret_cast<const char*>(address); break;
                    case DT_SYMTAB: symbols = reinterpret_cast<const Elf64_Sym*>(address); break;
                    case DT_JMPREL: slots = reinterpret_cast<const Elf64_Rela*>(address); break;
                    case DT_PLTRELSZ: count = dyn->d_un.d_val / sizeof(Elf64_Rela); break;
                    case DT_PLTREL: if (dyn->d_un.d_val != DT_RELA) return 1; break;
                }
            }
        }
        if (!strings || !symbols || !slots) return 1;
        for (size_t i = 0; i < count; ++i) {
            const auto& slot = slots[i];
            if (ELF64_R_TYPE(slot.r_info) != R_AARCH64_JUMP_SLOT) continue;
            const char* name = strings + symbols[ELF64_R_SYM(slot.r_info)].st_name;
            if (strcmp(name, target.symbol) != 0) continue;
            auto* resolved = reinterpret_cast<const uintptr_t*>(target.base + slot.r_offset);
            target.matches = *resolved == target.expected;
            break;
        }
        return 1;
    }, &lookup);
    return lookup.matches;
}

bool checkForcePathBinding(const void* module) {
    return checkBinding(module, "_Z14get_force_pathPc", reinterpret_cast<uintptr_t>(&get_force_path));
}
