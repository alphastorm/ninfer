#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace durable_test {

inline void check(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

struct Temp {
    std::filesystem::path path;
    Temp() {
        auto name = (std::filesystem::temp_directory_path() / "ninfer-durable-XXXXXX").string();
        if (!::mkdtemp(name.data())) throw std::runtime_error("failed to make test directory");
        path = std::move(name);
    }
    ~Temp() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    Temp(const Temp&) = delete;
    Temp& operator=(const Temp&) = delete;
};

inline void write(const std::filesystem::path& file, std::string_view data) {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.write(data.data(), data.size());
    output.close();
}

inline std::string read(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("missing fixture file");
    return {std::istreambuf_iterator<char>(input), {}};
}

template <typename Test>
int run(Test test) {
    try { test(); return 0; }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}

} // namespace durable_test
