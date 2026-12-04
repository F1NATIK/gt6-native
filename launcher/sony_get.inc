// Downloads the player's missing Sony files straight from Sony's own PS3 update servers, on the player's press:
// the PS3 system software (PS3UPDAT.PUP 4.93) and the game updates 1.02 to 1.22. Sony serves it over plain http, so every file is checked against the
// SHA-256 this build expects before it's kept; anything else is deleted. Nothing is hosted or shipped by this project.
// Uses WinHTTP and BCrypt. Included by gt6_launcher.cpp after key_finder.inc.

namespace sonyget {

using std::string;
using std::wstring;

// PS3UPDAT.PUP 4.93 (EU), the firmware the build's modules come from.
const wchar_t kPupList[] = L"http://feu01.ps3.update.playstation.net/update/ps3/list/eu/ps3-updatelist.txt";
const wchar_t kPupUrl[] = L"http://deu01.ps3.update.playstation.net/update/ps3/image/eu/2026_0318_a2b60b6ac1d2e49e230144345616927c/PS3UPDAT.PUP";
const char kPupSha[] = "158471FD834F8EA8036136B6AAB43CD86C7BA73D79CA30E0AF3C0FE0001CF365";
const unsigned long long kPupSize = 206197916;

inline bool sony_host(const wchar_t* host) {
    const wchar_t suffix[] = L".ps3.update.playstation.net";
    const size_t n = wcslen(host), s = wcslen(suffix);
    return n > s && !_wcsicmp(host + n - s, suffix);
}

// GET to a file, hashing as it goes. Only Sony's update hosts; http or https.
inline bool fetch(const wstring& url, const wstring& path, keyfind::Download* p, string* sha_hex, string* err, unsigned long long base = 0) {
    URL_COMPONENTS u{};
    u.dwStructSize = sizeof(u);
    wchar_t host[256], upath[2048];
    u.lpszHostName = host, u.dwHostNameLength = 256, u.lpszUrlPath = upath, u.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || !(sony_host(host) || !_wcsicmp(host, L"b0.ww.np.dl.playstation.net"))) return *err = "not a Sony update address", false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 || BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        return *err = "no SHA-256 on this PC", false;
    }
    FILE* out = path.empty() ? nullptr : _wfopen(path.c_str(), L"wb");
    bool ok = path.empty() || out;
    if (!ok) *err = "can't write the file";
    HINTERNET ses = ok ? WinHttpOpen(L"GT6Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0) : nullptr;
    HINTERNET con = ses ? WinHttpConnect(ses, host, u.nPort, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", upath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
    if (ok && !(req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr))) {
        ok = false, *err = "can't reach Sony's update server (no internet?)";
    }
    if (ok) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status != 200) ok = false, *err = "Sony's server answered " + std::to_string(status);
    }
    if (ok && p && !base) {
        wchar_t len[32];
        DWORD sz = sizeof(len);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, len, &sz, WINHTTP_NO_HEADER_INDEX)) p->total = _wcstoui64(len, nullptr, 10);
    }
    std::vector<unsigned char> buf(1 << 20);
    unsigned long long got_all = 0;
    std::string text;  // kept when there's no file (small lists)
    while (ok) {
        if (p && p->cancel) {
            ok = false, *err = "cancelled";
            break;
        }
        DWORD got = 0;
        if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got)) {
            ok = false, *err = "the download stopped";
            break;
        }
        if (!got) break;
        BCryptHashData(hash, buf.data(), got, 0);
        if (out && fwrite(buf.data(), 1, got, out) != got) ok = false, *err = "the disk is full or can't be written";
        if (!out && text.size() < (1u << 20)) text.append((const char*)buf.data(), got);
        got_all += got;
        if (p) p->done = base + got_all;
    }
    unsigned char h[32];
    if (ok && BCryptFinishHash(hash, h, 32, 0) >= 0 && sha_hex) *sha_hex = keyfind::hex(h, 32);
    if (!out && sha_hex && ok) *sha_hex += "\n" + text;  // (list fetches: hash, newline, body)
    if (out) fclose(out);
    if (!ok && !path.empty()) DeleteFileW(path.c_str());
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    return ok;
}

// Sony's current EU firmware address from its update list, else the one known to hold 4.93.
inline wstring pup_url() {
    string body, err;
    if (fetch(kPupList, L"", nullptr, &body, &err)) {
        const string mark = "SystemSoftwareVersion=4.9300;CDN=";
        for (size_t at = body.find(mark); at != string::npos; at = body.find(mark, at + 1)) {
            const size_t from = at + mark.size(), end = body.find(';', from);
            const string u = body.substr(from, end == string::npos ? string::npos : end - from);
            if (u.size() > 20 && u.compare(u.size() - 13, 13, "/PS3UPDAT.PUP") == 0) return wstring(u.begin(), u.end());
        }
    }
    return kPupUrl;
}

// Downloads PS3UPDAT.PUP 4.93 into `dir`\\FIRMWARE. Returns the file's path, or "" with *err.
inline wstring get_pup(const wstring& dir, keyfind::Download* p, string* err) {
    const wstring fw = dir + L"\\FIRMWARE", path = fw + L"\\PS3UPDAT.PUP", part = path + L".part";
    CreateDirectoryW(fw.c_str(), nullptr);
    ULARGE_INTEGER free_bytes{};
    if (GetDiskFreeSpaceExW(fw.c_str(), &free_bytes, nullptr, nullptr) && free_bytes.QuadPart < kPupSize + (64ull << 20)) return *err = "not enough free space", L"";
    string sha;
    if (!fetch(pup_url(), part, p, &sha, err)) return L"";
    if (sha != kPupSha) {
        DeleteFileW(part.c_str());
        *err = "the file Sony sent isn't firmware 4.93 (Sony may have released a newer one)";
        return L"";
    }
    if (!MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part.c_str());
        *err = "can't save PS3UPDAT.PUP";
        return L"";
    }
    return path;
}

// GT6 (BCES01893) updates on Sony's server, from Sony's own update list, with the SHA-256 of each whole pkg.
struct Update {
    int version;  // 102 = 1.02
    unsigned long long size;
    const wchar_t* url;
    const char* sha256;
};
const Update kUpdates[] = {
    {102, 1315387312, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0102-V0101-PE.pkg", "A61726A172961AA33F2D7ABAEFC087B5897F7970CABE0F8D2A6065CF5B65336B"},
    {103, 102857792, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0103-V0100-PE.pkg", "DEA99E43CBDD0662B95B915D98B26173E7B73D6E8A676EA85BE17C52FB61726F"},
    {104, 223699280, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0104-V0100-PE.pkg", "2C6CFCB323D77A2F8D698C643403BFD95C528950902AD891DE8CFEB8AAFC0960"},
    {105, 104507968, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0105-V0100-PE.pkg", "1152C99B54B7A9F61856E7AD31D4C8812885CB468226209586352980037438B9"},
    {106, 308954240, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0106-V0100-PE.pkg", "9CED9E8D618135355F65FDB19250C68A95F221B4C36FFA090DAD31259C6EE86B"},
    {107, 1006648464, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0107-V0100-PE.pkg", "69AA232E8411F6E5EFCD92CFF575BD24030ABAB8D61AFAA659CE89CFD281FE65"},
    {108, 1546878976, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0108-V0100-PE.pkg", "80F33D3E13CA91E66B1D73DAC2D10BDE9DB54B46723BC4AB993B2A0C6F6F152B"},
    {109, 626582896, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0109-V0100-PE.pkg", "586C70FBD4780111164687EC1458444416D03648A1AF72038378F4B75E4BC5FD"},
    {110, 2217258064, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0110-V0100-PE.pkg", "AB7F37205C794DCDAFF7559E5DA2A577AC37CB7EB7402231CC75D31325664876"},
    {111, 30865776, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0111-V0100-PE.pkg", "0CA3EB255A1111C733EF48F301DC1775DE41DA86568DD46E633A0C251A976C49"},
    {112, 506497408, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0112-V0100-PE.pkg", "34516C1595318C4A8581F466A391FB59ED82CAACA91D33A5E5132997F11C0C66"},
    {113, 9830320, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0113-V0100-PE.pkg", "A56221E61E6D589D1CBA27E3AAB3AD31D53CFC833CEC10ECADC06044EDEA5D43"},
    {114, 574299472, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0114-V0100-PE.pkg", "06B8C9A33337F51CCD8BDFD0976FED1851797FE149640E7386FC67543B22143D"},
    {115, 617542576, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0115-V0100-PE.pkg", "42FB66487CA74CC8514E4D0E03E8CCEDA1BCAC92D80E730432A59F15E1F2632F"},
    {116, 561702416, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0116-V0100-PE.pkg", "958EDE9A9C02EA5E666C185C449EBB1483611099F4C6C6F5788E1C4621182C28"},
    {117, 415587168, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0117-V0100-PE.pkg", "EE8ADC3F96AF4F39583BF4730364164402545A5ABF206CD39A364E0A8196AF21"},
    {118, 215434256, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0118-V0100-PE.pkg", "45A1BC01C726BBEEBC47804CA8069C347AD3CE4C202DAD925E94C5EC274FEAAA"},
    {119, 282711744, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0119-V0100-PE.pkg", "A63E64868B7345D504BA46352EE8A1CCB0A4978EF05B2A98522EEE8AB8D4CBFD"},
    {120, 325353952, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0120-V0100-PE.pkg", "101525D98B7F7B606E8B851786783E2117D102D85A4D1D0999DCB2B68E865379"},
    {121, 193535024, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0121-V0100-PE.pkg", "476F2B27C08D6C7EEB7ED2A00A7F1547D2F266B463D46B47EBBA7E3ACB5093CA"},
    {122, 36344400, L"http://b0.ww.np.dl.playstation.net/tppkg/np/BCES01893/BCES01893_T359/b80952de9329a9ba/EP9001-BCES01893_00-0000000000000000-A0122-V0100-PE.pkg", "EECE1A7F538C27382AE672E1A3F3CCE96E4235E3A95877F47FBF1BD690571714"},
};

// Downloads these update versions into `dir`\\UPDATES, oldest first, each kept only when its SHA-256 matches.
// Stops at the first failure; what came down before it stays. Returns how many were saved.
inline int get_updates(const wstring& dir, const std::vector<int>& versions, keyfind::Download* p, string* err) {
    const wstring up = dir + L"\\UPDATES";
    CreateDirectoryW(up.c_str(), nullptr);
    unsigned long long total = 0;
    for (const Update& u : kUpdates)
        if (std::find(versions.begin(), versions.end(), u.version) != versions.end()) total += u.size;
    ULARGE_INTEGER free_bytes{};
    if (GetDiskFreeSpaceExW(up.c_str(), &free_bytes, nullptr, nullptr) && free_bytes.QuadPart < total + (256ull << 20)) {
        *err = "not enough free space (the updates need " + std::to_string((total >> 30) + 1) + " GB)";
        return 0;
    }
    if (p) p->total = total, p->done = 0;
    unsigned long long base = 0;
    int saved = 0;
    for (const Update& u : kUpdates) {
        if (std::find(versions.begin(), versions.end(), u.version) == versions.end()) continue;
        const wstring name = wstring(u.url).substr(wstring(u.url).find_last_of(L'/') + 1);
        const wstring path = up + L"\\" + name, part = path + L".part";
        string sha;
        if (!fetch(u.url, part, p, &sha, err, base ? base : 1)) return saved;  // (base 1: keep the overall total)
        if (sha != u.sha256) {
            DeleteFileW(part.c_str());
            *err = "update " + std::to_string(u.version / 100) + "." + (u.version % 100 < 10 ? "0" : "") + std::to_string(u.version % 100) +
                   " from Sony didn't match the expected file";
            return saved;
        }
        if (!MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(part.c_str());
            *err = "can't save " + string(name.begin(), name.end());
            return saved;
        }
        base += u.size;
        saved++;
    }
    return saved;
}

}  // namespace sonyget
