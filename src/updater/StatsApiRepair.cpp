#include "updater/StatsApiRepair.hpp"

#include "core/config/StatsApiIni.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace UpdaterStatsApiRepair {
    namespace {
        namespace fs = std::filesystem;

        int Failure(int fallback, DWORD error = GetLastError()) {
            return error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD ? kPermissionDenied : fallback;
        }

        struct File {
            HANDLE handle;
            ~File() {
                if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            }

            bool Close() {
                const bool closed = CloseHandle(handle) != FALSE;
                handle = INVALID_HANDLE_VALUE;
                return closed;
            }
        };

        int ReadContents(HANDLE file, std::string& contents, int failure) {
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(file, &size)) return Failure(failure);
            if (size.QuadPart > 16 * 1024 * 1024) return failure;
            contents.resize(static_cast<size_t>(size.QuadPart));
            DWORD bytes = 0;
            if (!ReadFile(file, contents.data(), static_cast<DWORD>(contents.size()), &bytes, nullptr)) return Failure(failure);
            return bytes == contents.size() ? 0 : failure;
        }

        class StagedFile {
          public:
            ~StagedFile() {
                if (!path.empty()) DeleteFileW(path.c_str());
            }

            int Write(const fs::path& destination, const std::string& contents, decltype(&::WriteFile) write, int failure) {
                auto name = destination;
                name += L".omnistats." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
                File staged{CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
                if (staged.handle == INVALID_HANDLE_VALUE) return Failure(failure);
                path = std::move(name);
                DWORD bytes = 0;
                if (!write(staged.handle, contents.data(), static_cast<DWORD>(contents.size()), &bytes, nullptr)) return Failure(failure);
                if (bytes != contents.size()) return failure;
                if (!FlushFileBuffers(staged.handle) || !SetFilePointerEx(staged.handle, {}, nullptr, FILE_BEGIN)) return Failure(failure);
                std::string verified;
                if (const int error = ReadContents(staged.handle, verified, failure)) return error;
                if (verified != contents) return failure;
                return staged.Close() ? 0 : Failure(failure);
            }

            int Publish(const fs::path& destination, bool replace, int failure) {
                const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
                if (!MoveFileExW(path.c_str(), destination.c_str(), flags)) return Failure(failure);
                path.clear();
                return 0;
            }

          private:
            fs::path path;
        };

        int Backup(const fs::path& path, bool replace, const std::string& contents, decltype(&::WriteFile) write) {
            const DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                const auto error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND) return Failure(3, error);
            } else {
                if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return 3;
                if (!replace) return 0;
                if (attrs & FILE_ATTRIBUTE_READONLY) return 3;
            }
            StagedFile backup;
            if (const int error = backup.Write(path, contents, write, 3)) return error;
            return backup.Publish(path, replace, 3);
        }

        std::string Rewrite(const std::string& contents, int port) {
            const std::string_view ending = contents.find("\r\n") == std::string::npos ? "\n" : "\r\n";
            std::vector<std::string> lines;
            size_t pos = 0;
            while (pos < contents.size()) {
                const size_t next = contents.find('\n', pos);
                auto& line = lines.emplace_back(contents, pos, next - pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (next == std::string::npos) break;
                pos = next + 1;
            }
            const auto rewritten = StatsApiIni::RewriteExporterSection(lines, port);
            const auto values = StatsApiIni::ReadExporterValues(rewritten);
            if (values.packetSendRate != 30.0f || values.port != port) return {};

            std::string replacement;
            replacement.reserve(contents.size() + 64);
            for (const auto& line : rewritten) {
                replacement += line;
                replacement += ending;
            }
            if (contents.empty() || contents.back() != '\n') replacement.resize(replacement.size() - ending.size());
            return replacement;
        }
    }

    int FixConfigStrictHeadless(const std::string& requestedPath, int expectedPort, decltype(&::WriteFile) write) {
        const std::filesystem::path requested(requestedPath);
        if (!StatsApiIni::IsStatsApiFileName(requested) || expectedPort < 1 || expectedPort > 65535) return 2;
        const auto target = StatsApiIni::EffectiveConfigPath(requested);
        const DWORD attrs = GetFileAttributesW(target.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) return Failure(2);
        if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return 2;
        if (attrs & FILE_ATTRIBUTE_READONLY) return 5;

        // Deny concurrent edits until both backups and the replacement are safe.
        File source{CreateFileW(target.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (source.handle == INVALID_HANDLE_VALUE) return Failure(4);
        std::string original;
        if (const int error = ReadContents(source.handle, original, 4)) return error;
        if (original.find('\0') != std::string::npos) return 4;
        const auto replacement = Rewrite(original, expectedPort);
        if (replacement.empty()) return 5;
        if (replacement == original) return 0;

        StagedFile staged;
        if (const int error = staged.Write(target, replacement, write, 5)) return error;
        if (const int error = Backup(target.native() + L".omnistats.bak", false, original, write)) return error;
        if (const int error = Backup(target.native() + L".omnistats.latest.bak", true, original, write)) return error;
        if (StatsApiIni::EffectiveConfigPath(requested) != target) return 5;
        if (!source.Close()) return Failure(4);
        return staged.Publish(target, true, 5);
    }

} // namespace UpdaterStatsApiRepair
