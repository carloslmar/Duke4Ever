#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct LoadedElf {
    uint32_t base = 0, entry = 0, phdr = 0, phnum = 0, phent = 0, end = 0;
    std::string interp;
};
// Load an ARM ELF from a guest path. Returns false and sets err on failure.
bool load_elf(const std::string& gpath, LoadedElf& out, std::string& err);
// Build the initial process stack; returns the initial sp.
uint32_t build_stack(const LoadedElf& exe, const LoadedElf& interp, const std::vector<std::string>& argv,
                     const std::vector<std::string>& envp);
