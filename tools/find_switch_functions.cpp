// Prints the `functions` entries config/BigBumpin.toml needs for functions that
// contain a jump table but have no .pdata entry.
//
// Without a .pdata entry XenonRecomp's analyser ends such a function at its
// `bctr`, so every case label is "outside the function" and is generated as a
// bare `return;` (Finding 193). This walks the real control flow instead,
// following every jump table label, to find where the function ends.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <file.h>
#include <image.h>
#include <xbox.h>
#include <xex.h>

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        printf("Usage: FindSwitchFunctions [XEX] [switch table TOML] [generated ppc_func_mapping.cpp]\n");
        return 1;
    }

    const auto file = LoadFile(argv[1]);
    std::ifstream toml(argv[2]), mapping(argv[3]);
    if (file.empty() || !toml || !mapping)
    {
        fprintf(stderr, "Failed to load input files\n");
        return 1;
    }
    auto image = Image::ParseImage(file.data(), file.size());

    const Section* code = nullptr;
    auto inCode = [&](uint32_t a) { return code != nullptr && a >= code->base && a < code->base + code->size; };
    auto word = [&](uint32_t a) { return ByteSwap(*reinterpret_cast<const uint32_t*>(code->data + (a - code->base))); };

    std::map<uint32_t, std::vector<uint32_t>> tables; // `lis` address -> labels
    std::string line;
    for (uint32_t base = 0, value = 0; std::getline(toml, line);)
    {
        if (sscanf(line.c_str(), "base = 0x%X", &value) == 1) tables[base = value];
        else if (sscanf(line.c_str(), " 0x%X,", &value) == 1) tables[base].push_back(value);
    }

    std::set<uint32_t> generated;
    while (std::getline(mapping, line))
    {
        uint32_t address;
        if (sscanf(line.c_str(), " { 0x%X,", &address) == 1 && address != 0) generated.insert(address);
    }

    const auto& pdata = *image.Find(".pdata");
    std::map<uint32_t, uint32_t> pdataSize;
    auto* entries = reinterpret_cast<const uint32_t*>(pdata.data);
    for (size_t i = 0; i + 1 < pdata.size / 4; i += 2)
    {
        IMAGE_CE_RUNTIME_FUNCTION fn;
        fn.BeginAddress = ByteSwap(entries[i]);
        fn.Data = ByteSwap(entries[i + 1]);
        if (fn.BeginAddress != 0) pdataSize[fn.BeginAddress] = fn.FunctionLength * 4;
    }

    std::set<uint32_t> starts; // addresses known to start another function
    for (const auto& [address, size] : pdataSize) starts.insert(address);
    for (const auto& section : image.sections)
    {
        if (!(section.flags & SectionFlags_Code)) continue;
        code = &section;
        for (uint32_t a = section.base; inCode(a); a += 4)
        {
            const uint32_t op = word(a);
            if ((op >> 26) == 18 && (op & 3) == 1) starts.insert(a + ((int32_t)(op << 6) >> 6 & ~3));
        }
    }

    std::set<uint32_t> done;
    uint32_t previousEnd = 0;
    for (const auto& [base, unused] : tables)
    {
        code = nullptr;
        for (const auto& section : image.sections)
        {
            if ((section.flags & SectionFlags_Code) && base >= section.base && base < section.base + section.size) code = &section;
        }
        auto owner = generated.upper_bound(base);
        if (code == nullptr || owner == generated.begin()) continue;
        const uint32_t start = *--owner;
        if (pdataSize.count(start) || !done.insert(start).second) continue;
        if (start < previousEnd) continue; // a fragment the analyser cut off the previous function

        std::set<uint32_t> seen;
        std::vector<uint32_t> work{ start };
        uint32_t end = start;
        bool ok = true;
        while (!work.empty())
        {
            uint32_t a = work.back();
            work.pop_back();
            while (inCode(a) && seen.insert(a).second)
            {
                if (a != start && starts.count(a)) { seen.erase(a); break; } // tail call or fallthrough into another function
                end = std::max(end, a + 4);
                const uint32_t op = word(a), primary = op >> 26;
                const bool always = ((op >> 21) & 0x14) == 0x14;
                auto follow = [&](uint32_t target) { if (target >= start) work.push_back(target); };
                if (primary == 18 && !(op & 1)) { follow(a + ((int32_t)(op << 6) >> 6 & ~3)); break; }
                if (primary == 16 && !(op & 1)) follow(a + (int16_t)(op & 0xFFFC));
                if (primary == 19 && ((op >> 1) & 0x3FF) == 16 && !(op & 1) && always) break; // blr
                if (primary == 19 && ((op >> 1) & 0x3FF) == 528 && !(op & 1)) // bctr
                {
                    auto table = tables.upper_bound(a);
                    if (table != tables.begin() && a - (--table)->first <= 0x30)
                    {
                        for (uint32_t label : table->second) follow(label);
                    }
                    if (always) break;
                }
                a += 4;
            }
        }
        for (const auto& [table, labels] : tables)
        {
            if (table < start || table >= end) continue;
            for (uint32_t label : labels) ok &= label >= start && label < end;
        }
        if (!ok) fprintf(stderr, "0x%X: some labels are still outside 0x%X-0x%X\n", start, start, end);
        previousEnd = end;
        printf("    { address = 0x%X, size = 0x%X },\n", start, end - start);
    }
    return 0;
}
