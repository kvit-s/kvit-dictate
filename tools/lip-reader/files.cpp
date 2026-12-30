// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "files.h"

#include <miniz.h>
#include <memory>

#include <cstdio>
#include <stdexcept>

namespace lips {

fs::path numbered(const fs::path& folder, const wchar_t* prefix, int number) {
    wchar_t name[64];
    swprintf_s(name, L"%ls-%02d.npz", prefix, number);
    return folder / name;
}

void write_archive(const fs::path& path, const std::function<void(const AddEntry&)>& fill) {
    auto tmp = fs::path(path).replace_extension(".tmp");
    FILE* handle = nullptr;
    _wfopen_s(&handle, tmp.c_str(), L"wb");
    std::unique_ptr<FILE, decltype(&fclose)> out(handle, fclose);
    if (!out) throw std::runtime_error("Cannot create the file.");
    mz_zip_archive zip{};
    try {
        if (!mz_zip_writer_init_cfile(&zip, out.get(), 0)) throw std::runtime_error("Cannot start the archive.");
        fill([&](const char* name, const void* bytes, size_t size) {
            if (!mz_zip_writer_add_mem(&zip, name, bytes, size, MZ_NO_COMPRESSION))
                throw std::runtime_error("Cannot write the archive. Check free disk space.");
        });
        if (!mz_zip_writer_finalize_archive(&zip) || !mz_zip_writer_end(&zip) || fclose(out.release()))
            throw std::runtime_error("Could not finish writing the file.");
        fs::rename(tmp, path);
    } catch (...) {
        if (zip.m_pState) mz_zip_writer_end(&zip);
        out.reset();
        std::error_code ec;
        fs::remove(tmp, ec);
        throw;
    }
}

void save_clip(const fs::path& file, const Clip& clip, const std::string& text, const Take* take) {
    write_archive(file, [&](const AddEntry& add) {
        auto array = [&](const char* name, const std::string& type, const std::string& shape,
                         const void* data, size_t size) {
            std::string header = "{'descr': '" + type + "', 'fortran_order': False, 'shape': (" + shape + "), }";
            header.resize(117, ' ');
            std::string entry("\x93NUMPY\x01\x00\x76\x00", 10);
            entry += header + "\n";
            entry.append(static_cast<const char*>(data), size);
            add(name, entry.data(), entry.size());
        };
        const auto shape = std::to_string(clip.mouth.size(0)) + ", 96, 96";
        array("lip.npy", "|u1", shape, clip.mouth.data_ptr(), clip.mouth.nbytes());
        if (clip.face.defined()) array("face.npy", "|u1", shape, clip.face.data_ptr(), clip.face.nbytes());
        if (take) {
            array("index.npy", "<i4", "", &take->index, sizeof(int));
            array("seconds.npy", "<f8", "", &take->seconds, sizeof(double));
            array("fps.npy", "<f8", "", &take->fps, sizeof(double));
            array("tracked.npy", "<f8", "", &take->tracked, sizeof(double));
        } else {
            // The English FLARE vocabulary uses ASCII for the decoded text.
            std::u32string words(text.begin(), text.end());
            array("text.npy", "<U" + std::to_string(words.size()), "", words.data(), words.size() * 4);
        }
    });
}

}  // namespace lips
