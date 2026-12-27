// Resolves every file of an extracted copy of the disc through XdvdfsImage and
// checks that it is found with the right size, whatever case the caller uses.
// Usage: XdvdfsLookupTest <iso> <extracted-dir>. Exits 77 (skipped) without them,
// since the disc image is never committed.

#include "../host/xdvdfs.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>

namespace fs = std::filesystem;

int main(int argc, char** argv)
{
    if (argc < 3 || !fs::exists(argv[1]) || !fs::is_directory(argv[2]))
    {
        printf("SKIP: disc image or extracted directory not available\n");
        return 77;
    }

    XdvdfsImage image;
    if (!image.Open(argv[1]))
    {
        printf("FAIL: cannot open disc image\n");
        return 1;
    }

    const fs::path root = argv[2];
    int checked = 0, failed = 0;
    for (const auto& file : fs::recursive_directory_iterator(root))
    {
        if (!file.is_regular_file() || file.path().filename() == ".DS_Store")
        {
            continue;
        }

        const std::string original = fs::relative(file.path(), root).generic_string();
        std::string lower = original, upper = original;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return (char)std::toupper(c); });

        for (const std::string& name : { original, lower, upper })
        {
            XdvdfsEntry entry;
            checked++;
            if (!image.ResolvePath(name, entry) || entry.isDirectory || entry.fileSize != file.file_size())
            {
                failed++;
                printf("FAIL: %s\n", name.c_str());
            }
        }
    }

    XdvdfsEntry entry;
    checked++;
    if (image.ResolvePath("Packages/no_such_file.xen", entry))
    {
        failed++;
        printf("FAIL: resolved a file that does not exist\n");
    }

    printf("%d lookups, %d failed\n", checked, failed);
    return failed == 0 ? 0 : 1;
}
