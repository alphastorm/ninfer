#include "core/sha256.h"

#include <iostream>

int main() {
    using namespace ninfer::crypto;
    const std::string abc = "abc";
    Sha256 short_input;
    short_input.update(std::as_bytes(std::span(abc)).first(1));
    short_input.update(std::as_bytes(std::span(abc)).subspan(1));
    const std::string block(1000, 'a');
    Sha256 long_input;
    for (int i = 0; i < 1000; ++i) long_input.update(std::as_bytes(std::span(block)));
    if (sha256_hex(short_input.finish()) != "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" ||
        sha256_hex(long_input.finish()) != "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0" ||
        sha256_hex(sha256({})) != "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") {
        std::cerr << "SHA-256 known-answer mismatch\n";
        return 1;
    }
}
