// Appends the jump tables XenonAnalyse misses to its switch table TOML.
//
// XenonAnalyse only accepts a jump table that follows a bounds check
// (cmplwi + bgt/ble). When the original compiler could prove the index is in
// range it emitted no check, and XenonRecomp then turns the `bctr` into a
// failing indirect call that silently skips the rest of the function
// (Finding 192). In this title those tables are always inline, directly after
// the `bctr`, so the size is known without a bound: the table ends where the
// first case label starts.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <disasm.h>
#include <file.h>
#include <image.h>
#include <xbox.h>

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        printf("Usage: FindUnboundedSwitches [input XEX file path] [switch table TOML to append to]\n");
        return 1;
    }

    const auto file = LoadFile(argv[1]);
    std::ifstream in(argv[2]);
    if (file.empty() || !in)
    {
        printf("Failed to load input files\n");
        return 1;
    }
    const std::string known((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    auto image = Image::ParseImage(file.data(), file.size());
    static constexpr int kPattern[] = { PPC_INST_LIS, PPC_INST_ADDI, PPC_INST_RLWINM, PPC_INST_LWZX, PPC_INST_MTCTR, PPC_INST_BCTR };
    constexpr size_t kCount = std::size(kPattern);

    std::string out;
    int found = 0;
    for (const auto& section : image.sections)
    {
        if (!(section.flags & SectionFlags_Code))
        {
            continue;
        }

        auto* code = reinterpret_cast<const uint32_t*>(section.data);
        const size_t words = section.size / 4;
        for (size_t i = 0; i + kCount < words; i++)
        {
            const uint32_t base = uint32_t(section.base + i * 4);
            ppc_insn insn[kCount];
            bool match = true;
            for (size_t j = 0; j < kCount && match; j++)
            {
                ppc::Disassemble(&code[i + j], base + uint32_t(j) * 4, insn[j]);
                match = insn[j].opcode != nullptr && insn[j].opcode->id == kPattern[j];
            }
            if (!match)
            {
                continue;
            }

            char header[32];
            snprintf(header, sizeof(header), "base = 0x%X\n", base);
            const uint32_t table = (insn[0].operands[1] << 16) + insn[1].operands[2];
            if (known.find(header) != std::string::npos || table != base + kCount * 4)
            {
                continue;
            }

            std::vector<uint32_t> labels;
            uint32_t firstLabel = uint32_t(section.base + section.size);
            for (size_t w = i + kCount; w < words && section.base + w * 4 < firstLabel; w++)
            {
                const uint32_t label = ByteSwap(code[w]);
                if (label < section.base || label >= section.base + section.size || (label & 3) != 0)
                {
                    labels.clear();
                    break;
                }
                labels.push_back(label);
                if (label > table) // a case can also jump back, to a loop before the table
                {
                    firstLabel = std::min(firstLabel, label);
                }
            }
            if (labels.empty())
            {
                printf("Skipping 0x%X: no valid inline table\n", base);
                continue;
            }

            char line[64];
            out += "[[switch]]\n";
            out += header;
            snprintf(line, sizeof(line), "r = %u\ndefault = 0x%X\nlabels = [\n", insn[2].operands[1], firstLabel);
            out += line;
            for (uint32_t label : labels)
            {
                snprintf(line, sizeof(line), "    0x%X,\n", label);
                out += line;
            }
            out += "]\n\n";
            printf("0x%X: r%u, %zu cases\n", base, insn[2].operands[1], labels.size());
            found++;
        }
    }

    if (found != 0)
    {
        std::ofstream(argv[2], std::ios::app) << "# ---- UNBOUNDED INLINE JUMPTABLE (FindUnboundedSwitches) ----\n" << out;
    }
    printf("%d table(s) added\n", found);
    return 0;
}
