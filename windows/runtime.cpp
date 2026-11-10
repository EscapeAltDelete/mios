#include "runtime.h"
#include "dependency-hashes.h"
#include <libavcodec/version_major.h>
#include <libavutil/version.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <sddl.h>
#include <aclapi.h>
#include <delayimp.h>
#include <memory>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace {
using Local = std::unique_ptr<void, decltype(&LocalFree)>;
void required(bool success, const char *operation) {
    if (!success) throw std::runtime_error(std::string(operation) + ": Windows error " + std::to_string(GetLastError()));
}
void crypto(NTSTATUS status) {
    if (status < 0) throw std::runtime_error("Dependency SHA-256 failed: " + std::to_string(status));
}
std::string digest(const void *data, DWORD size) {
    BYTE hash[32];
    crypto(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(const_cast<void *>(data)), size, hash, sizeof hash));
    std::string text;
    for (BYTE byte : hash) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", byte); text += hex; }
    return text;
}
struct Security {
    std::vector<BYTE> token;
    Local descriptor{nullptr, LocalFree};
    std::wstring sid;
    SECURITY_ATTRIBUTES attributes{sizeof attributes, nullptr, FALSE};
    Security() {
        Handle processToken;
        HANDLE raw;
        required(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw), "Open application security token"); processToken.reset(raw);
        DWORD size = 0;
        GetTokenInformation(raw, TokenUser, nullptr, 0, &size);
        required(GetLastError() == ERROR_INSUFFICIENT_BUFFER, "Size application user token");
        token.resize(size);
        required(GetTokenInformation(raw, TokenUser, token.data(), size, &size), "Read application user token");
        LPWSTR text = nullptr;
        required(ConvertSidToStringSidW(user(), &text), "Read application user SID");
        Local sidMemory(text, LocalFree); sid = text;
        std::wstring sddl = L"O:" + sid + L"D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;" + sid + L")";
        PSECURITY_DESCRIPTOR security = nullptr;
        required(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &security, nullptr), "Create private application permissions");
        descriptor.reset(security); attributes.lpSecurityDescriptor = security;
    }
    PSID user() const { return reinterpret_cast<const TOKEN_USER *>(token.data())->User.Sid; }
    void verify(HANDLE file, SE_OBJECT_TYPE type = SE_FILE_OBJECT, bool protectedAcl = false) const {
        PSID owner = nullptr; PACL acl = nullptr; PSECURITY_DESCRIPTOR raw = nullptr;
        DWORD status = GetSecurityInfo(file, type, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &acl, nullptr, &raw);
        Local memory(raw, LocalFree);
        if (status != ERROR_SUCCESS || !owner || !EqualSid(owner, user()) || !acl)
            throw std::runtime_error("Application cache ownership or permissions are invalid");
        SECURITY_DESCRIPTOR_CONTROL control; DWORD revision;
        required(GetSecurityDescriptorControl(raw, &control, &revision), "Read cache security control");
        if (protectedAcl && !(control & SE_DACL_PROTECTED)) throw std::runtime_error("Application cache permissions must be private and protected");
        BYTE system[SECURITY_MAX_SID_SIZE]; DWORD bytes = sizeof system;
        required(CreateWellKnownSid(WinLocalSystemSid, nullptr, system, &bytes), "Read system SID");
        for (DWORD index = 0; index < acl->AceCount; ++index) {
            void *entry = nullptr; required(GetAce(acl, index, &entry), "Read cache access permissions");
            auto *ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
            if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
                (!EqualSid(&ace->SidStart, user()) && !EqualSid(&ace->SidStart, system)))
                throw std::runtime_error("Application cache grants access to another account");
        }
    }
};
const Security &security() { static const Security value; return value; }
BY_HANDLE_FILE_INFORMATION information(HANDLE file, bool directory = false) {
    BY_HANDLE_FILE_INFORMATION value;
    required(GetFileInformationByHandle(file, &value), "Inspect application cache object");
    if ((value.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !!(value.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory || (!directory && value.nNumberOfLinks != 1))
        throw std::runtime_error("Application cache contains a reparse point, hard link or unexpected object");
    return value;
}
Handle directory(const std::filesystem::path &path, bool privateDirectory = true) {
    if (!CreateDirectoryW(path.c_str(), privateDirectory ? const_cast<SECURITY_ATTRIBUTES *>(&security().attributes) : nullptr))
        required(GetLastError() == ERROR_ALREADY_EXISTS, "Create application directory");
    Handle file(CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    required(file.get() != INVALID_HANDLE_VALUE, "Open application directory");
    information(file.get(), true); if (privateDirectory) security().verify(file.get(), SE_FILE_OBJECT, true);
    return file;
}
Handle readFile(const std::filesystem::path &path, bool privateFile = true, bool deleting = false) {
    Handle file(CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL | (deleting ? DELETE : 0), FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) return {};
    required(file.get() != INVALID_HANDLE_VALUE, "Open application dependency");
    information(file.get()); if (privateFile) security().verify(file.get());
    return file;
}
std::string fileHash(HANDLE file) {
    auto info = information(file);
    if (info.nFileSizeHigh || !info.nFileSizeLow) throw std::runtime_error("Invalid dependency file size");
    Handle mapping(CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr));
    required(mapping.get() != nullptr, "Map dependency for integrity verification");
    auto *bytes = MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0);
    required(bytes != nullptr, "Read dependency for integrity verification");
    std::unique_ptr<const void, decltype(&UnmapViewOfFile)> view(bytes, UnmapViewOfFile);
    return digest(bytes, info.nFileSizeLow);
}
void remove(HANDLE file) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    required(SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof disposition), "Remove unused application cache object");
}
void writeFile(const std::filesystem::path &path, const void *bytes, DWORD size) {
    Handle file(CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, const_cast<SECURITY_ATTRIBUTES *>(&security().attributes),
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    required(file.get() != INVALID_HANDLE_VALUE, "Create private dependency file");
    try {
        DWORD written = 0;
        while (written < size) {
            DWORD count;
            required(WriteFile(file.get(), static_cast<const BYTE *>(bytes) + written, size - written, &count, nullptr) && count, "Write embedded dependency");
            written += count;
        }
    } catch (...) { remove(file.get()); throw; }
}
void copyPrivateFile(HANDLE source, const std::filesystem::path &destination) {
    auto info = information(source);
    if (info.nFileSizeHigh) throw std::runtime_error("Application file exceeds the supported size");
    if (!info.nFileSizeLow) { writeFile(destination, nullptr, 0); return; }
    Handle mapping(CreateFileMappingW(source, nullptr, PAGE_READONLY, 0, 0, nullptr)); required(mapping.get() != nullptr, "Map application file");
    const void *bytes = MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0); required(bytes != nullptr, "Read application file");
    std::unique_ptr<const void, decltype(&UnmapViewOfFile)> view(bytes, UnmapViewOfFile); writeFile(destination, bytes, info.nFileSizeLow);
}
struct Spec { const wchar_t *name; unsigned resource; const char *hash; };
constexpr Spec specs[] = {{L"avutil-61.dll", 201, MIOS_AVUTIL_SHA256}, {L"avcodec-63.dll", 202, MIOS_AVCODEC_SHA256}};
std::array<std::string, 2> embeddedHashes() { return {specs[0].hash, specs[1].hash}; }
std::string hashPair(const std::array<std::string, 2> &hashes) { auto text = hashes[0] + hashes[1]; return digest(text.data(), static_cast<DWORD>(text.size())); }
std::string validHash(std::string text) {
    if (text.size() != 64) throw std::runtime_error("A decoder SHA-256 must contain exactly 64 hexadecimal characters");
    for (char &c : text) { if (c >= 'A' && c <= 'F') c = static_cast<char>(c + 'a' - 'A'); if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) throw std::runtime_error("Invalid decoder SHA-256"); }
    return text;
}
std::array<std::string, 2> selectedHashes() {
    auto file = readFile(applicationDirectory() / L"decoder.txt");
    if (!file.get()) return embeddedHashes();
    auto info = information(file.get());
    if (info.nFileSizeHigh || info.nFileSizeLow != 129) throw std::runtime_error("Invalid decoder selection file");
    char data[129]; DWORD read;
    required(ReadFile(file.get(), data, sizeof data, &read, nullptr) && read == sizeof data, "Read decoder selection");
    if (data[64] != '\n') throw std::runtime_error("Invalid decoder selection separator");
    return {validHash(std::string(data, 64)), validHash(std::string(data + 65, 64))};
}
Handle extractionMutex() {
    auto &permissions = security();
    Handle mutex(CreateMutexW(const_cast<SECURITY_ATTRIBUTES *>(&permissions.attributes), FALSE, (L"Local\\mios.runtime." + permissions.sid).c_str()));
    required(mutex.get() != nullptr, "Open private dependency extraction lock");
    permissions.verify(mutex.get(), SE_KERNEL_OBJECT);
    DWORD wait = WaitForSingleObject(mutex.get(), 5000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) throw std::runtime_error("Dependency preparation lock failed or timed out");
    return mutex;
}
void cleanCaches(const std::filesystem::path &root, const std::wstring &current) {
    WIN32_FIND_DATAW entry;
    HANDLE raw = FindFirstFileW((root / L"runtime-*").c_str(), &entry);
    if (raw == INVALID_HANDLE_VALUE) { required(GetLastError() == ERROR_FILE_NOT_FOUND, "List dependency cache versions"); return; }
    std::unique_ptr<void, decltype(&FindClose)> search(raw, FindClose);
    do {
        std::wstring name = entry.cFileName;
        if (name == current || name.size() != 72 || name.find_first_not_of(L"0123456789abcdef", 8) != std::wstring::npos) continue;
        Handle version(CreateFileW((root / name).c_str(), DELETE | READ_CONTROL | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (version.get() == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION) continue;
        required(version.get() != INVALID_HANDLE_VALUE, "Open obsolete dependency cache");
        information(version.get(), true); security().verify(version.get(), SE_FILE_OBJECT, true);
        std::array<Handle, 2> files;
        for (size_t index = 0; index < 2; ++index) files[index] = readFile(root / name / specs[index].name, true, true);
        for (auto &file : files) if (file.get()) { remove(file.get()); file.reset(); }
        remove(version.get());
    } while (FindNextFileW(raw, &entry));
    required(GetLastError() == ERROR_NO_MORE_FILES, "Enumerate dependency cache versions");
}
void loadLibraries(const std::filesystem::path &version, HMODULE (&modules)[2]) {
    constexpr unsigned major[] = {LIBAVUTIL_VERSION_MAJOR, LIBAVCODEC_VERSION_MAJOR};
    const char *exports[] = {"avutil_version", "avcodec_version"};
    for (size_t index = 0; index < 2; ++index) {
        required(GetModuleHandleW(specs[index].name) == nullptr, "Reject an already loaded decoder library");
        if (GetEnvironmentVariableW(L"MIOS_TEST_DECODER", nullptr, 0))
            std::fprintf(stderr, "mios runtime: loading DLL %zu\n", index);
        modules[index] = LoadLibraryExW((version / specs[index].name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        required(modules[index] != nullptr, "Load verified private decoder");
        auto function = reinterpret_cast<unsigned (__cdecl *)()>(GetProcAddress(modules[index], exports[index]));
        if (!function || (function() >> 16) != major[index]) throw std::runtime_error("Replacement decoder ABI major version mismatch");
        if (GetEnvironmentVariableW(L"MIOS_TEST_DECODER", nullptr, 0))
            std::fprintf(stderr, "mios runtime: DLL %zu ABI verified\n", index);
    }
    for (const char *name : {"avutil-61.dll", "avcodec-63.dll"}) {
        if (GetEnvironmentVariableW(L"MIOS_TEST_DECODER", nullptr, 0))
            std::fprintf(stderr, "mios runtime: binding %s\n", name);
        if (FAILED(__HrLoadAllImportsForDll(name))) throw std::runtime_error("Replacement decoder does not provide the required ABI");
    }
}
FARPROC WINAPI delayHook(unsigned notification, PDelayLoadInfo info) {
    if (notification == dliNotePreLoadLibrary && (!std::strcmp(info->szDll, "avutil-61.dll") || !std::strcmp(info->szDll, "avcodec-63.dll")))
        return reinterpret_cast<FARPROC>(GetModuleHandleA(info->szDll));
    return nullptr;
}
}
extern "C" const PfnDliHook __pfnDliNotifyHook2 = delayHook;

std::pair<const void *, DWORD> resource(unsigned id) {
    HRSRC entry = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!entry) throw std::runtime_error("Required embedded application resource is missing");
    const void *data = LockResource(LoadResource(nullptr, entry)); DWORD size = SizeofResource(nullptr, entry);
    if (!data || !size) throw std::runtime_error("Read embedded application resource failed");
    return {data, size};
}
const std::filesystem::path &applicationDirectory() {
    static const auto path = [] {
        PWSTR downloads = nullptr;
        HRESULT status = SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &downloads);
        if (FAILED(status)) throw std::runtime_error("Locate per-user application storage failed");
        Local memory(downloads, LocalFree);
        return std::filesystem::path(downloads) / L"mios" / L"application";
    }();
    return path;
}
// Decoder DLLs stay loaded for the process lifetime after delay-import binding.
// Unloading them while the executable retains resolved import pointers is unsafe.
void RuntimeLibraries::load() {
    const bool diagnostic = GetEnvironmentVariableW(L"MIOS_TEST_DECODER", nullptr, 0) != 0;
    if (diagnostic) std::fputs("mios runtime: load entry\n", stderr);
    for (auto [id, expected] : {std::pair{101u, MIOS_CAPTURE_SHA256}, std::pair{102u, MIOS_ENTITLEMENTS_SHA256}}) {
        auto [data, size] = resource(id);
        if (digest(data, size) != expected) throw std::runtime_error("Embedded iPad component SHA-256 mismatch");
    }
    auto root = applicationDirectory();
    directories.push_back(directory(root.parent_path(), false)); directories.push_back(directory(root));
    auto mutex = extractionMutex();
    std::unique_ptr<void, decltype(&ReleaseMutex)> unlock(mutex.get(), ReleaseMutex);
    auto pending = readFile(root / L"decoder.pending", true, true); if (pending.get()) { remove(pending.get()); pending.reset(); }
    auto settings = readFile(root / L"settings.ini");
    if (!settings.get()) {
        auto previous = readFile(root.parent_path() / L"settings.ini", false);
        if (previous.get()) copyPrivateFile(previous.get(), root / L"settings.ini");
        else writeFile(root / L"settings.ini", nullptr, 0);
    }
    settings.reset();
    if (diagnostic) std::fputs("mios runtime: security and settings ready\n", stderr);
    auto hashes = selectedHashes(); auto id = hashPair(hashes);
    if (diagnostic) std::fputs("mios runtime: selected hashes read\n", stderr);
    auto version = root / (L"runtime-" + std::wstring(id.begin(), id.end())); directories.push_back(directory(version));
    for (size_t index = 0; index < 2; ++index) {
        const auto &spec = specs[index];
        auto [embedded, size] = resource(spec.resource);
        if (digest(embedded, size) != spec.hash) throw std::runtime_error("Embedded decoder SHA-256 mismatch");
        auto path = version / spec.name;
        auto file = readFile(path);
        bool verified = file.get() && fileHash(file.get()) == hashes[index];
        if (file.get() && !verified) {
            file.reset(); file = readFile(path, true, true);
            if (file.get()) { remove(file.get()); file.reset(); }
        }
        if (!file.get()) {
            if (hashes != embeddedHashes()) throw std::runtime_error("Selected replacement decoder is missing or damaged; reinstall it or use --reset-decoder");
            writeFile(path, embedded, size); file = readFile(path);
        }
        if (!file.get() || (!verified && fileHash(file.get()) != hashes[index])) throw std::runtime_error("Extracted decoder SHA-256 mismatch");
        files[index] = std::move(file);
    }
    if (diagnostic) std::fputs("mios runtime: cached DLLs verified, loading\n", stderr);
    loadLibraries(version, modules);
    if (diagnostic) std::fputs("mios runtime: library binding succeeded\n", stderr);
    cleanCaches(root, version.filename().wstring());
    if (diagnostic) std::fputs("mios runtime: cleanup succeeded\n", stderr);
}
void RuntimeLibraries::install(const std::filesystem::path &source, const std::string &utilHash, const std::string &codecHash) {
    directories.push_back(directory(applicationDirectory().parent_path(), false)); directories.push_back(directory(applicationDirectory()));
    auto mutex = extractionMutex(); std::unique_ptr<void, decltype(&ReleaseMutex)> unlock(mutex.get(), ReleaseMutex);
    std::array<std::string, 2> hashes{validHash(utilHash), validHash(codecHash)};
    std::array<Handle, 2> inputs;
    for (size_t index = 0; index < 2; ++index) {
        inputs[index] = readFile(source / specs[index].name, false);
        if (!inputs[index].get() || fileHash(inputs[index].get()) != hashes[index]) throw std::runtime_error("Replacement decoder does not match the explicitly supplied SHA-256");
    }
    auto id = hashPair(hashes); auto version = applicationDirectory() / (L"runtime-" + std::wstring(id.begin(), id.end()));
    directories.push_back(directory(version));
    for (size_t index = 0; index < 2; ++index) {
        auto path = version / specs[index].name; auto existing = readFile(path);
        if (existing.get()) { if (fileHash(existing.get()) != hashes[index]) throw std::runtime_error("Replacement cache integrity mismatch"); files[index] = std::move(existing); continue; }
        copyPrivateFile(inputs[index].get(), path);
        auto copied = readFile(path); if (!copied.get() || fileHash(copied.get()) != hashes[index]) throw std::runtime_error("Replacement decoder copy failed verification");
        files[index] = std::move(copied);
    }
    loadLibraries(version, modules);
    auto selection = applicationDirectory() / L"decoder.txt"; auto pending = applicationDirectory() / L"decoder.pending";
    auto previous = readFile(pending, true, true); if (previous.get()) { remove(previous.get()); previous.reset(); }
    auto old = readFile(selection); old.reset();
    std::string text = hashes[0] + '\n' + hashes[1]; writeFile(pending, text.data(), static_cast<DWORD>(text.size()));
    required(MoveFileExW(pending.c_str(), selection.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH), "Select verified replacement decoder");
}
void RuntimeLibraries::reset() {
    directories.push_back(directory(applicationDirectory().parent_path(), false)); directories.push_back(directory(applicationDirectory()));
    auto mutex = extractionMutex(); std::unique_ptr<void, decltype(&ReleaseMutex)> unlock(mutex.get(), ReleaseMutex);
    auto selection = readFile(applicationDirectory() / L"decoder.txt", true, true); if (selection.get()) remove(selection.get());
}
