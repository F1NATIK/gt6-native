// DLC check for the launcher: what the player has supplied for GT6's DLC, and what is missing.
// Reads only file headers and names; holds no keys. Mirrors the runtime's rules (runtime/lv2/npdrm.h):
//  - DLC files: <dev_hdd0>\game\BCES01893\USRDIR\vou\*.edat, run tree first (plain files win), then the RPCS3 tree
//  - licences: <dev_hdd0>\home\00000001\exdata\<content id>.rap, in either tree
//  - key file: the caller's keys_file (see game_updates.inc), names only checked here
// Needs <map>, <set>, <string>, <vector> and the launcher's file_exists / folder_of.

struct DlcStatus {
    int packs = 0;        // DLC files found
    int ready = 0;        // usable now (plain, or licence + keys present)
    std::vector<wstring> problems;  // one line per problem, for a message box
};

inline DlcStatus dlc_check(const wstring& hdd0, const wstring& hdd0_read, const wstring& keys_file) {
    DlcStatus st;
    const wstring vou = L"\\game\\BCES01893\\USRDIR\\vou\\", exdata = L"\\home\\00000001\\exdata\\";
    // key names present in the player's key file
    std::set<std::string> keys;
    if (FILE* f = _wfopen(keys_file.c_str(), L"rb")) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string l = line;
            size_t eq = l.find('=');
            if (eq == std::string::npos || l[0] == '#' || l[0] == ';') continue;
            std::string n = l.substr(0, eq);
            n.erase(0, n.find_first_not_of(" \t"));
            n.erase(n.find_last_not_of(" \t") + 1);
            if (!n.empty()) keys.insert(n);
        }
        fclose(f);
    }
    std::map<wstring, wstring> files;  // name -> full path; run tree wins
    for (const wstring& root : {hdd0_read, hdd0}) {
        if (root.empty()) continue;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((root + vou + L"*.edat").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do files[fd.cFileName] = root + vou + fd.cFileName;
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::set<wstring> missing_keys;
    for (auto& [name, path] : files) {
        st.packs++;
        unsigned char hd[0x90] = {};
        FILE* f = _wfopen(path.c_str(), L"rb");
        size_t got = f ? fread(hd, 1, sizeof(hd), f) : 0;
        if (f) fclose(f);
        bool npd = got == sizeof(hd) && !memcmp(hd, "NPD\0", 4);
        if (!npd) {
            st.ready++;  // plain, already decrypted
            continue;
        }
        auto be = [&](int o) { return (unsigned)hd[o] << 24 | (unsigned)hd[o + 1] << 16 | (unsigned)hd[o + 2] << 8 | hd[o + 3]; };
        unsigned version = be(4), license = be(8), flags = be(0x80);
        char cid[0x31] = {};
        memcpy(cid, hd + 0x10, 0x30);
        wstring wcid(cid, cid + strlen(cid));
        bool ok = true;
        std::vector<const char*> need;
        if (flags & 0x08) need.push_back(version == 4 ? "EDAT_KEY_1" : "EDAT_KEY_0");
        if (flags & 0x01000000) need.push_back("SDAT_KEY");
        else if ((license & 3) == 3) need.push_back("NP_OMAC_KEY_2");
        else {
            for (const char* n : {"RAP_KEY", "RAP_PBOX", "RAP_E1", "RAP_E2"}) need.push_back(n);
            bool rap = (!hdd0.empty() && file_exists(hdd0 + exdata + wcid + L".rap")) ||
                       (!hdd0_read.empty() && file_exists(hdd0_read + exdata + wcid + L".rap"));
            if (!rap) {
                st.problems.push_back(L"Licence missing for " + name + L": " + wcid + L".rap");
                ok = false;
            }
        }
        for (const char* n : need)
            if (!keys.count(n)) {
                missing_keys.insert(wstring(n, n + strlen(n)));
                ok = false;
            }
        if (ok) st.ready++;
    }
    if (!missing_keys.empty()) {
        wstring l = keys.empty() ? L"No key file at " + keys_file : L"The key file " + keys_file + L" is missing";
        if (!keys.empty()) {
            bool first = true;
            for (auto& k : missing_keys) l += (first ? L" " : L", ") + k, first = false;
        }
        st.problems.insert(st.problems.begin(), l);
    }
    return st;
}
