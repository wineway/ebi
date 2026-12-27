#include <cstdint>
#include <iostream>

// demo.abi.json specifies a status code and a 16-byte integer result slot.
extern "C" std::uint32_t ebi_4_demo_main_0(__int128* result);

int main() {
    __int128 result{};
    if (const auto status = ebi_4_demo_main_0(&result)) {
        std::cerr << "Ebi status " << status << '\n';
        return 1;
    }
    if (result != 42)
        return 1;
    std::cout << static_cast<int>(result) << '\n';
}
