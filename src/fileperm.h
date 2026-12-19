// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef CORGICOIN_FILEPERM_H
#define CORGICOIN_FILEPERM_H

#include <filesystem>
#include <string>

#ifdef WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <vector>
#endif

/**
 * Let only the user who runs the node (and the system account) open a file that holds keys or a login. Elsewhere the files
 * are already made that way (mode 0600, umask 077) and this does nothing; on Windows a new file takes the permissions of its
 * directory, so a dump or a backup written to a shared folder was readable by whoever can read the folder.
 * False when the permissions could not be set, as on a file system that has none (FAT).
 */
inline bool RestrictToOwner(const std::filesystem::path& path)
{
#ifdef WIN32
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
        return false;
    DWORD nSize = 0;
    GetTokenInformation(hToken, TokenUser, nullptr, 0, &nSize);
    std::vector<unsigned char> vUser(nSize);
    const bool fUser = nSize && GetTokenInformation(hToken, TokenUser, vUser.data(), nSize, &nSize);
    CloseHandle(hToken);
    LPWSTR pszSid = nullptr;
    if (!fUser || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(vUser.data())->User.Sid, &pszSid))
        return false;
    // a protected list (nothing inherited): full access for this user and for SYSTEM
    const std::wstring strList = std::wstring(L"D:P(A;;FA;;;") + pszSid + L")(A;;FA;;;SY)";
    LocalFree(pszSid);
    PSECURITY_DESCRIPTOR pDescriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(strList.c_str(), SDDL_REVISION_1, &pDescriptor, nullptr))
        return false;
    BOOL fPresent = FALSE, fDefaulted = FALSE;
    PACL pDacl = nullptr;
    bool fOk = GetSecurityDescriptorDacl(pDescriptor, &fPresent, &pDacl, &fDefaulted) && fPresent;
    if (fOk)
    {
        std::wstring strPath = path.wstring();
        fOk = SetNamedSecurityInfoW(&strPath[0], SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                    nullptr, nullptr, pDacl, nullptr) == ERROR_SUCCESS;
    }
    LocalFree(pDescriptor);
    return fOk;
#else
    (void)path;
    return true;
#endif
}

/** RestrictToOwner for the file a wallet backup to strDest wrote: a directory gets the wallet file strFile in it. */
inline bool RestrictBackupToOwner(const std::string& strDest, const std::string& strFile)
{
    std::filesystem::path path(strDest);
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec))
        path /= strFile;
    return RestrictToOwner(path);
}

#endif
