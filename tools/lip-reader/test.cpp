// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "reader.h"

#include <miniz.h>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

using std::string;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class F>
void rejects(F f) {
    try {
        f();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("Invalid input was accepted.");
}

struct Example {
    lips::fs::path path = L"clip-\u03bb-" + std::to_wstring(
        std::chrono::steady_clock::now().time_since_epoch().count()) + L".npz";
    ~Example() {
        std::error_code ec;
        lips::fs::remove(path, ec);
    }

    void write(std::initializer_list<std::pair<string, string>> entries) const {
        mz_zip_archive zip{};
        check(mz_zip_writer_init_heap(&zip, 0, 0), "ZIP initialization failed.");
        for (const auto& [name, data] : entries)
            check(mz_zip_writer_add_mem(&zip, name.c_str(), data.data(), data.size(), 0), "ZIP write failed.");
        void* bytes = nullptr;
        size_t size = 0;
        check(mz_zip_writer_finalize_heap_archive(&zip, &bytes, &size), "ZIP directory failed.");
        mz_zip_writer_end(&zip);
        std::ofstream out(path, std::ios::binary);
        out.write(static_cast<char*>(bytes), size);
        mz_free(bytes);
        check(out.good(), "Cannot create test archive.");
    }
};

string images(int count, char fill) {
    string header = "{'descr': '|u1', 'fortran_order': False, 'shape': (" +
                    std::to_string(count) + ", 96, 96), }";
    header.resize(117, ' ');
    return string("\x93NUMPY\x01\x00\x76\x00", 10) + header + "\n" + string(count * 96 * 96, fill);
}

void test() {
    Example file;
    string mouth = images(2, 21), faces = images(2, 36);
    file.write({{"lip.npy", mouth}, {"face.npy", faces}, {"text.npy", "never read this"}});
    auto clip = lips::read_clip(file.path);
    check(clip.mouth.size(0) == 2 && clip.mouth.data_ptr<uint8_t>()[0] == 21 &&
          clip.face.data_ptr<uint8_t>()[2 * 96 * 96 - 1] == 36, "Wrong frame data.");

    file.write({{"lip.npy", mouth}});
    check(!lips::read_clip(file.path).face.defined(), "Expected a mouth-only clip.");

    auto bad_clip = [&] { lips::read_clip(file.path); };
    file.write({{"face.npy", faces}});
    rejects(bad_clip);
    file.write({{"lip.npy", mouth}, {"face.npy", images(1, 20)}});
    rejects(bad_clip);
    file.write({{"lip.npy", mouth.substr(0, mouth.size() - 1)}});
    rejects(bad_clip);
    file.write({{"lip.npy", images(0, 0)}});
    rejects(bad_clip);
    file.write({{"lip.npy", images(513, 0)}});
    rejects(bad_clip);
    mouth.replace(mouth.find("|u1"), 3, "|O8");
    file.write({{"lip.npy", mouth}});
    rejects(bad_clip);
    file.write({{"bad/data.pkl", "unknown model"}});
    rejects([&] { lips::load_model(file.path); });
    std::ofstream(file.path, std::ios::binary) << "incomplete archive";
    rejects(bad_clip);
}

}  // namespace

int main() {
    try {
        test();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
