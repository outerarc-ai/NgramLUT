#include "ngramlut/shared_table.hpp"

#include <cstring>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: ngramlut_shared_table <posix-name>\n";
        return 2;
    }

    const std::string name = argv[1];
    try {
        // In production, one loader creates the object from verified checkpoint
        // data. Other inference processes only call open_shared_table(name).
        auto creator = ngramlut::SharedTableCreator::create(
            {name, {"demo-shared-v1", 1024, 128, 128, 0}, 0600});
        auto data = creator.writable_data();
        for (std::size_t row = 0; row < 1024; ++row) {
            auto* destination = data.data() + row * 128;
            std::memset(destination, static_cast<int>(row & 0xffU), 128);
        }
        creator.publish();

        auto table = ngramlut::open_shared_table(name);
        std::cout << "published " << table->manifest().row_count << " rows; "
                  << "first byte of row 42="
                  << static_cast<int>(table->row(42)[0]) << '\n';
        std::cout << "shared object published; call unlink_shared_table(\""
                  << name << "\") after all readers have finished\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
