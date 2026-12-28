// Known-answer test for the SHA-256 behind the residency records. The records
// carry their own checksums, so a test that computes its expectation with the
// same library would pass even if every digest were wrong.
#include "profiling_common.h"

#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace {

int failures = 0;

void expect_digest(const char* name, std::string_view bytes, std::string_view expected) {
    const auto digest = lemon::residency::profiling_internal::sha256_hex(bytes);
    if (digest && *digest == expected) {
        std::cout << "[PASS] " << name << '\n';
        return;
    }
    ++failures;
    std::cout << "[FAIL] " << name << ": got "
              << (digest ? *digest : std::string("no digest")) << '\n';
}

} // namespace

int main() {
    // FIPS 180-4 example vectors.
    expect_digest("empty input", "",
                  "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    expect_digest("one block", "abc",
                  "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    expect_digest("two blocks",
                  "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                  "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    expect_digest("one million bytes", std::string(1000000, 'a'),
                  "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    // An embedded zero byte must not end the input.
    expect_digest("embedded zero", std::string_view("a\0b", 3),
                  "59b271ae1bbcb1d31d41929817f4b16fb439eb4f31520b5ad1d5ce98920a7138");
    return failures == 0 ? 0 : 1;
}
