#include "DataDirSecurity.h"

#if defined(ARCH_PORTDUINO) && defined(_WIN32)

// aclapi.h needs the winuser.h types that the build flags leave out; no Arduino header is included here.
#undef NOUSER
#include <windows.h>

#include <aclapi.h>
#include <sddl.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

// Full control for SYSTEM and Administrators, nothing inherited from ProgramData.
static const wchar_t *const DIRECTORY_SDDL = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
static const wchar_t *const FILE_SDDL = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)";

// ProgramData lets Users add entries to any subdirectory, so that alone is not a sign of tampering.
// Every entry is checked on its own instead.
static const DWORD TAKEOVER_RIGHTS = DELETE | WRITE_DAC | WRITE_OWNER;
static const DWORD UNTRUSTED_DIRECTORY_RIGHTS = TAKEOVER_RIGHTS | FILE_DELETE_CHILD;
static const DWORD UNTRUSTED_FILE_RIGHTS = TAKEOVER_RIGHTS | FILE_WRITE_DATA | FILE_APPEND_DATA;

struct HandleCloser {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
struct LocalFreer {
    void operator()(void *memory) const { LocalFree(memory); }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;
using UniqueDescriptor = std::unique_ptr<void, LocalFreer>;

static bool refuse(const std::wstring &path, const char *reason, DWORD error = ERROR_SUCCESS)
{
    char narrow[1024] = "";
    WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, narrow, sizeof(narrow) - 1, nullptr, nullptr);
    fprintf(stderr, "Refusing data directory: '%s' %s", narrow, reason);
    if (error != ERROR_SUCCESS)
        fprintf(stderr, " (error %lu)", error);
    fprintf(stderr, "\n");
    return false;
}

static bool isTrusted(PSID sid)
{
    return IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
}

static bool grantsUntrusted(PACL dacl, DWORD forbidden)
{
    if (!dacl)
        return true; // a null DACL grants everyone everything

    GENERIC_MAPPING mapping = {FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    for (DWORD i = 0; i < dacl->AceCount; i++) {
        void *entry = nullptr;
        if (!GetAce(dacl, i, &entry))
            return true;
        const ACE_HEADER *header = static_cast<const ACE_HEADER *>(entry);
        if (header->AceType == ACCESS_DENIED_ACE_TYPE || (header->AceFlags & INHERIT_ONLY_ACE))
            continue;
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
            return true;
        ACCESS_ALLOWED_ACE *allowed = static_cast<ACCESS_ALLOWED_ACE *>(entry);
        DWORD mask = allowed->Mask;
        MapGenericMask(&mask, &mapping);
        if ((mask & forbidden) && !isTrusted(&allowed->SidStart))
            return true;
    }
    return false;
}

// Each directory is locked before it is enumerated, so nothing can be added behind the walk.
static bool secureEntry(const std::wstring &path, bool isRoot)
{
    // No FILE_SHARE_DELETE: the entry cannot be renamed away while it is being handled.
    HANDLE raw = CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE)
        return refuse(path, "cannot be opened", GetLastError());
    UniqueHandle handle(raw);

    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(raw, &info))
        return refuse(path, "cannot be inspected", GetLastError());
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return refuse(path, "is a link or junction");
    const bool isDirectory = info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    if (isRoot && !isDirectory)
        return refuse(path, "is not a directory");
    if (!isDirectory && info.nNumberOfLinks > 1)
        return refuse(path, "has more than one hard link");

    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR current = nullptr;
    DWORD error = GetSecurityInfo(raw, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
                                  &dacl, nullptr, &current);
    if (error != ERROR_SUCCESS)
        return refuse(path, "has unreadable permissions", error);
    UniqueDescriptor currentHolder(current);
    if (!owner || !isTrusted(owner))
        return refuse(path, "is not owned by SYSTEM or Administrators");
    if (grantsUntrusted(dacl, isDirectory ? UNTRUSTED_DIRECTORY_RIGHTS : UNTRUSTED_FILE_RIGHTS))
        return refuse(path, "can be modified by other accounts");

    PSECURITY_DESCRIPTOR locked = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(isDirectory ? DIRECTORY_SDDL : FILE_SDDL, SDDL_REVISION_1, &locked,
                                                              nullptr))
        return refuse(path, "cannot be locked down", GetLastError());
    UniqueDescriptor lockedHolder(locked);
    // Unlike SetSecurityInfo() this leaves the children alone, so their original ACLs are still there to check.
    if (!SetKernelObjectSecurity(raw, DACL_SECURITY_INFORMATION, locked))
        return refuse(path, "cannot be locked down", GetLastError());

    if (!isDirectory)
        return true;

    std::error_code listError;
    std::filesystem::directory_iterator entry{std::filesystem::path(path), listError};
    while (!listError && entry != std::filesystem::directory_iterator()) {
        if (!secureEntry(entry->path().wstring(), false))
            return false;
        entry.increment(listError);
    }
    if (listError)
        return refuse(path, "cannot be listed", listError.value());
    return true;
}

bool windowsSecureDataDir(const char *dataDir)
{
    wchar_t wide[MAX_PATH];
    if (!MultiByteToWideChar(CP_ACP, 0, dataDir, -1, wide, MAX_PATH)) {
        fprintf(stderr, "Refusing data directory: invalid path\n");
        return false;
    }
    // Resolves the "\." the MSI appends, which would otherwise traverse a junction at the root.
    wchar_t full[MAX_PATH];
    const DWORD length = GetFullPathNameW(wide, MAX_PATH, full, nullptr);
    if (length == 0 || length >= MAX_PATH) {
        fprintf(stderr, "Refusing data directory: invalid path\n");
        return false;
    }
    std::wstring root(full);
    while (root.size() > 3 && root.back() == L'\\')
        root.pop_back();
    if (root.size() <= 3) {
        fprintf(stderr, "Refusing data directory: a drive root is not a data directory\n");
        return false;
    }
    return secureEntry(root, true);
}

#endif
