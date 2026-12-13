// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "TerminalRelinkPatch.h"
#include <vector>

template<class Check>
void CheckTerminalRelinkPatch(Check&& check)
{
    using namespace Clipboard::TerminalRelink::Patch;
    const auto fixture = [](bool og, bool chained) {
        std::vector<std::byte> image(0x4000, std::byte{0});
        const auto put = [&](std::size_t offset, const auto& value) { std::memcpy(image.data() + offset, &value, sizeof(value)); };
        IMAGE_DOS_HEADER dos{}; dos.e_magic = IMAGE_DOS_SIGNATURE; dos.e_lfanew = 0x80; put(0, dos);
        IMAGE_NT_HEADERS64 nt{}; nt.Signature = IMAGE_NT_SIGNATURE;
        nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
        nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        nt.OptionalHeader.NumberOfRvaAndSizes = IMAGE_NUMBEROF_DIRECTORY_ENTRIES;
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION] = {0x400, static_cast<DWORD>((chained ? 4 : 2) * sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY))};
        put(0x80, nt);
        const IMAGE_RUNTIME_FUNCTION_ENTRY root{0x1b00, chained ? 0x1b17u : 0x1ff0u, 0x600};
        put(0x400, root);
        image[0x600] = std::byte{1};
        if (chained) {
            put(0x40c, IMAGE_RUNTIME_FUNCTION_ENTRY{0x1b17,0x1fa0,0x700});
            put(0x418, IMAGE_RUNTIME_FUNCTION_ENTRY{0x1fa0,0x1ff0,0x720});
            image[0x700] = image[0x720] = std::byte{0x21};
            put(0x704, root); put(0x724, root);
        }
        put(chained ? 0x424 : 0x40c, IMAGE_RUNTIME_FUNCTION_ENTRY{0x2000,0x2100,0x740});
        image[0x740] = std::byte{1};
        std::fill(image.begin() + 0x1b00, image.begin() + 0x1ff0, std::byte{0x90});
        const std::array<std::uint8_t,16> old{0x48,0x89,0x54,0x24,0x10,0x48,0x89,0x4c,0x24,0x08,0x55,0x53,0x56,0x57,0x41,0x54};
        const std::array<std::uint8_t,16> modern{0x48,0x8b,0xc4,0x48,0x89,0x50,0x10,0x48,0x89,0x48,0x08,0x55,0x48,0x8d,0x68,0xc8};
        put(0x1b00, og ? old : modern);
        const std::array<std::uint8_t,4> before{0x48,0x8b,0x4d,static_cast<std::uint8_t>(og ? 0x6f : 0x48)};
        const std::array<std::uint8_t,5> after{0x48,0x8d,0x4d,static_cast<std::uint8_t>(og ? 0xb7 : 0xb8),0xe8};
        put(0x1fcc, before); image[0x1fd0] = std::byte{0xe8};
        put(0x1fd1, std::int32_t{0x3000 - 0x1fd5}); put(0x1fd5, after);
        return image;
    };
    for (bool og : {false, true}) {
        for (bool chained : {false, true}) {
            const auto image = fixture(og, chained);
            const auto site = Find(image, 0x2000, 0x3000, og);
            check(site && site->function == 0x1b00 && site->call == 0x1fd0 && site->end == 0x1ff0,
                "terminal call found in the complete chained-unwind function");
            check(!Find(image, 0x2000, 0x3000, !og), "wrong family argument/prologue layout rejected");
        }
    }
    auto image = fixture(false, true);
    check(!Find(std::span<const std::byte>{image.data(), 0x500}, 0x2000, 0x3000, false), "truncated PE rejected");
    check(!Find(image, 0x2001, 0x3000, false), "anchor must be an exact function start");
    image[0x1fd0] = std::byte{0x90};
    check(!Find(image, 0x2000, 0x3000, false), "modified call site is not overwritten");
    image = fixture(false, true); image[0x1fd1] ^= std::byte{1};
    check(!Find(image, 0x2000, 0x3000, false), "another hook's target is not overwritten");
    image = fixture(false, true); image[0x1fcf] = std::byte{0x49};
    check(!Find(image, 0x2000, 0x3000, false), "unreviewed argument source rejected");
    image = fixture(false, true); image[0x1b00] = std::byte{0xe9};
    check(!Find(image, 0x2000, 0x3000, false), "unreviewed entry patch rejected");
    image = fixture(false, true);
    const IMAGE_RUNTIME_FUNCTION_ENTRY cycle{0x1fa0,0x1ff0,0x720};
    std::memcpy(image.data()+0x724, &cycle, sizeof(cycle));
    check(!Find(image, 0x2000, 0x3000, false), "cyclic unwind chain rejected");
}
