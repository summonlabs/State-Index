// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include "persist_file.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace stateindex {

namespace {

bool write_and_flush(const std::filesystem::path& path, const std::vector<std::uint8_t>& data) {
#ifdef _WIN32
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    for (std::size_t done = 0; ok && done < data.size();) {
        const std::size_t left = data.size() - done;
        const DWORD part = left > (1u << 30) ? (1u << 30) : static_cast<DWORD>(left);
        DWORD written = 0;
        ok = ::WriteFile(h, data.data() + done, part, &written, nullptr) != 0 && written == part;
        done += written;
    }
    ok = ok && ::FlushFileBuffers(h) != 0;
    return ::CloseHandle(h) != 0 && ok;
#else
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = std::fflush(f) == 0 && ok;
    ok = ::fsync(::fileno(f)) == 0 && ok;
    return std::fclose(f) == 0 && ok;
#endif
}

bool replace(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) return true;
        // Another process that has the file open delays the replacement.
        const DWORD code = ::GetLastError();
        if (code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED) return false;
        ::Sleep(10);
    }
    return false;
#else
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    return !ec;
#endif
}

unsigned long process_number() {
#ifdef _WIN32
    return ::GetCurrentProcessId();
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

}  // namespace

std::vector<std::uint8_t> read_whole_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("persistence: cannot open " + path);
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    if (n < 0) throw std::runtime_error("persistence: cannot read " + path);
    f.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(n));
    if (n > 0) f.read(reinterpret_cast<char*>(buf.data()), n);
    if (!f) throw std::runtime_error("persistence: cannot read " + path);
    return buf;
}

void write_file_atomically(const std::string& path, const std::vector<std::uint8_t>& data) {
    static std::atomic<unsigned long> counter{0};
    std::filesystem::path tmp(path);
    tmp += "." + std::to_string(process_number()) + "-" + std::to_string(++counter) + ".tmp";
    if (!write_and_flush(tmp, data) || !replace(tmp, path)) {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        throw std::runtime_error("persistence: cannot write " + path);
    }
}

}  // namespace stateindex
