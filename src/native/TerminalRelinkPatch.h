// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Windows.h>
#include <Zydis/Zydis.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace Clipboard::TerminalRelink::Patch
{
    struct Site { std::uint32_t function{}, end{}, call{}; };

    template<class T>
    bool Read(std::span<const std::byte> image, std::size_t offset, T& value) noexcept
    {
        if (offset > image.size() || sizeof(T) > image.size() - offset) { return false; }
        std::memcpy(&value, image.data() + offset, sizeof(T));
        return true;
    }
    template<std::size_t N>
    bool Matches(std::span<const std::byte> image, std::size_t offset, const std::array<std::uint8_t, N>& bytes) noexcept
    {
        return offset <= image.size() && N <= image.size() - offset &&
            std::memcmp(image.data() + offset, bytes.data(), N) == 0;
    }

    inline std::optional<IMAGE_RUNTIME_FUNCTION_ENTRY> Root(
        std::span<const std::byte> image, IMAGE_RUNTIME_FUNCTION_ENTRY entry) noexcept
    {
        for (unsigned depth = 0; depth < 16; ++depth) {
            std::array<std::uint8_t, 4> info{};
            if (entry.BeginAddress >= entry.EndAddress || entry.EndAddress > image.size() ||
                !Read(image, entry.UnwindInfoAddress, info) || (info[0] & 7) != 1) { return std::nullopt; }
            if ((info[0] & 0x20) == 0) { return entry; } // UNW_FLAG_CHAININFO
            const auto offset = static_cast<std::size_t>(entry.UnwindInfoAddress) + ((4u + 2u * info[2] + 3u) & ~3u);
            if (!Read(image, offset, entry)) { return std::nullopt; }
        }
        return std::nullopt;
    }

    // Relocation anchors select the preceding chained-unwind function; decoded
    // instructions, argument setup, prologue and exact call target validate it.
    // No fixed runtime RVA/patch whitelist and no blind scan of the whole image.
    inline std::optional<Site> Find(std::span<const std::byte> image,
        std::uint32_t addConnection, std::uint32_t establishLinks, bool og) noexcept
    {
        IMAGE_DOS_HEADER dos{};
        IMAGE_NT_HEADERS64 nt{};
        if (!Read(image, 0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 ||
            !Read(image, static_cast<std::size_t>(dos.e_lfanew), nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
            nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
            nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION ||
            !addConnection || !establishLinks || addConnection >= image.size() || establishLinks >= image.size()) { return std::nullopt; }
        const auto directory = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (!directory.VirtualAddress || !directory.Size || directory.Size % sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY) != 0 ||
            directory.VirtualAddress > image.size() || directory.Size > image.size() - directory.VirtualAddress) { return std::nullopt; }
        const auto count = directory.Size / sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY);
        IMAGE_RUNTIME_FUNCTION_ENTRY prior{};
        bool found{};
        std::size_t anchorIndex{};
        for (std::size_t i = 0; i < count; ++i) {
            IMAGE_RUNTIME_FUNCTION_ENTRY current{};
            if (!Read(image, directory.VirtualAddress + i * sizeof(current), current)) { return std::nullopt; }
            if (current.BeginAddress == addConnection) { anchorIndex = i; found = i != 0; break; }
            prior = current;
        }
        const auto root = found ? Root(image, prior) : std::nullopt;
        if (!root || root->BeginAddress >= addConnection || addConnection - root->BeginAddress > 0x2000 ||
            prior.EndAddress > addConnection || addConnection - prior.EndAddress > 0x40) { return std::nullopt; }
        constexpr std::array<std::uint8_t, 16> originalEntry{0x48,0x89,0x54,0x24,0x10,0x48,0x89,0x4c,0x24,0x08,0x55,0x53,0x56,0x57,0x41,0x54};
        constexpr std::array<std::uint8_t, 16> modernEntry{0x48,0x8b,0xc4,0x48,0x89,0x50,0x10,0x48,0x89,0x48,0x08,0x55,0x48,0x8d,0x68,0xc8};
        if (!Matches(image, root->BeginAddress, og ? originalEntry : modernEntry)) { return std::nullopt; }
        ZydisDecoder decoder{};
        if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) { return std::nullopt; }
        Site site{root->BeginAddress, prior.EndAddress, 0};
        // Only the short function immediately before the reviewed anchor.
        for (std::size_t i = anchorIndex; i-- > 0;) {
            IMAGE_RUNTIME_FUNCTION_ENTRY entry{};
            if (!Read(image, directory.VirtualAddress + i * sizeof(entry), entry)) { return std::nullopt; }
            if (entry.BeginAddress < root->BeginAddress) { break; }
            const auto segmentRoot = Root(image, entry);
            if (!segmentRoot || segmentRoot->BeginAddress != root->BeginAddress || entry.EndAddress > addConnection) { return std::nullopt; }
            for (auto rva = entry.BeginAddress; rva < entry.EndAddress;) {
                ZydisDecodedInstruction instruction{};
                ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT]{};
                if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, image.data() + rva,
                    entry.EndAddress - rva, &instruction, operands)) || !instruction.length) { return std::nullopt; }
                if (instruction.mnemonic == ZYDIS_MNEMONIC_CALL && operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[0].imm.is_relative) {
                    ZyanU64 destination{};
                    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction, operands, rva, &destination))) { return std::nullopt; }
                    if (destination == establishLinks) {
                        const std::array<std::uint8_t, 4> before{0x48,0x8b,0x4d,static_cast<std::uint8_t>(og ? 0x6f : 0x48)};
                        const std::array<std::uint8_t, 5> after{0x48,0x8d,0x4d,static_cast<std::uint8_t>(og ? 0xb7 : 0xb8),0xe8};
                        if (site.call || instruction.length != 5 || image[rva] != std::byte{0xe8} || rva < root->BeginAddress + 4 ||
                            site.end - rva > 0x80 || !Matches(image, rva - 4, before) || !Matches(image, rva + 5, after)) { return std::nullopt; }
                        site.call = rva;
                    }
                }
                rva += instruction.length;
            }
        }
        if (!site.call) { return std::nullopt; }
        return site;
    }
}
