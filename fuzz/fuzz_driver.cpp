#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

extern "C" int tinyrpc_fuzz_one_input(const std::uint8_t* data, std::size_t size);

namespace {

bool run_file(const char* path) {
    std::FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        std::fprintf(stderr, "cannot open input file: %s\n", path);
        return false;
    }

    std::vector<std::uint8_t> bytes;
    std::uint8_t chunk[4096];
    std::size_t read_size = 0;
    while ((read_size = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
        bytes.insert(bytes.end(), chunk, chunk + read_size);
    }
    std::fclose(file);

    tinyrpc_fuzz_one_input(bytes.data(), bytes.size());
    return true;
}

}  // namespace

// The driver behind every fuzz target: replays the files it is handed. That is
// how honggfuzz feeds one input per run through its file placeholder, and how a
// saved crash is reproduced without the engine installed.
int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <input-file> [input-file...]\n", argv[0]);
        return 1;
    }

    int failures = 0;
    for (int index = 1; index < argc; ++index) {
        if (!run_file(argv[index])) {
            ++failures;
        }
    }
    return failures == 0 ? 0 : 1;
}
