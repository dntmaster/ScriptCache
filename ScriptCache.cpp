// ScriptCache: keeps the loose Papyrus scripts the game loads in one file (AE 1.6.1170).
//
// At every start the game opens ~2,900 loose Data\Scripts\*.pex one by one. On a hard disk whose
// file cache is cold that is ~33 ms each: 94.5 s of the start of 2026-11-30 (SkyLine.log).
//
// The game reads a script through SkyrimScript::Store (vtable at SkyrimSE.exe+190E0A8): Open(name)
// opens "Scripts/<name>.pex", Read / Seek / GetSize work on that stream, Close drops it. This plugin
// replaces those entries of the table:
//  - a script that is not a loose file (in an archive, missing) goes to the game's own functions;
//  - the first time a loose script is asked for, the game's own Open + Read fetch it, and the bytes
//    (and the path the game reports for it) are kept;
//  - after that the store is served from the kept bytes and no file is opened.
// The kept scripts are written to Data\SKSE\Plugins\ScriptCache.bin. At the next start an entry is
// used while the folder listing of Data\Scripts (one listing, no file opened) still gives the file
// the size and last write time it had.
//
// ponytail: a folder listing can be out of date for a hard link (Vortex deploys hard links) when
// the file was overwritten in place through its other name. So a background thread asks every cached
// file itself for its size and time (low I/O priority); one that differs is logged and dropped, the
// right version is read at the next start. To be right at once, delete ScriptCache.bin.
// ponytail: no CommonLib, no address library - raw offsets, 1.6.1170 only, and nothing is installed
// unless the table holds exactly the functions this was written against.
#include <windows.h>
#include <shlobj.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <io.h>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    // SkyrimScript::Store, the members the table's functions use.
    struct Store
    {
        void* vtable;
        char base[0x18];            // BSStorage
        std::uint64_t position;     // 20
        void* stream;               // 28 BSResource::Stream, null while served from the cache
        const char* relPath;        // 30 BSFixedString
        bool hasOpenFile;           // 38
        bool fileIsGood;            // 39
    };
    static_assert(offsetof(Store, position) == 0x20 && offsetof(Store, relPath) == 0x30 && offsetof(Store, hasOpenFile) == 0x38);

    struct Stamp
    {
        std::uint64_t size = 0, time = 0;
        bool operator==(const Stamp&) const = default;
    };

    struct Entry
    {
        Stamp listed;               // what the folder listing said when the script was read
        Stamp actual;               // what the file itself said then
        std::string relPath;        // what the game's Open put in Store::relPath
        std::string bytes;
        bool dead = false;          // found changed by the background check: not served, not written
    };

    // The game's functions (the self-test puts its own here).
    struct Originals
    {
        std::uint64_t (*getSize)(Store*);
        std::uint64_t (*getPosition)(Store*);
        std::uint32_t (*seek)(Store*, std::int32_t offset, std::int32_t mode);   // 0 = done
        std::uint32_t (*read)(Store*, std::uint32_t count, void* to);            // 0 = all read
        bool (*open)(Store*, const char* name);
        void (*close)(Store*);
        bool (*atEnd)(Store*);
    } orig{};
    void (*setRelPath)(Store*, const char*) = nullptr;

    constexpr char kMagic[8] = { 'P', 'E', 'X', 'C', 'A', 'C', 'H', '1' };
    std::wstring scriptsDir = L"Data\\Scripts\\", cachePath = L"Data\\SKSE\\Plugins\\ScriptCache.bin";

    std::unordered_map<std::string, Stamp> listing;        // lower-case script name -> folder listing; fixed once prepared
    std::unordered_map<std::string, Entry> cache;          // entries are never erased while running: an open store reads from one
    std::shared_mutex cacheLock;
    std::unordered_map<Store*, const Entry*> serving;      // stores open on the cache
    std::shared_mutex servingLock;
    std::shared_future<void> prepared;
    std::atomic<bool> dirty = false;
    std::atomic<ULONGLONG> lastOpen = 0;
    std::atomic<std::uint32_t> servedCount = 0, addedCount = 0;

    std::mutex logLock;
    FILE* logFile = nullptr;
    void Log(const char* a_format, ...)
    {
        std::lock_guard lock(logLock);
        if(!logFile) { return; }
        va_list args;
        va_start(args, a_format);
        std::vfprintf(logFile, a_format, args);
        va_end(args);
        std::fputc('\n', logFile);
        std::fflush(logFile);
    }

    std::string Lower(const char* a_text)
    {
        std::string out(a_text);
        for(char& c : out) { if(c >= 'A' && c <= 'Z') { c += 'a' - 'A'; } }
        return out;
    }

    Stamp StampOf(DWORD a_sizeHigh, DWORD a_sizeLow, FILETIME a_time)
    {
        return { (static_cast<std::uint64_t>(a_sizeHigh) << 32) | a_sizeLow, (static_cast<std::uint64_t>(a_time.dwHighDateTime) << 32) | a_time.dwLowDateTime };
    }

    // The file itself, not the folder's entry for it. {0, 0} when it cannot be asked.
    Stamp ActualStamp(const std::string& a_key)
    {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        const std::wstring path = scriptsDir + std::wstring(a_key.begin(), a_key.end()) + L".pex";
        return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ? StampOf(data.nFileSizeHigh, data.nFileSizeLow, data.ftLastWriteTime) : Stamp{};
    }

    void List()
    {
        WIN32_FIND_DATAW found;
        const HANDLE find = FindFirstFileExW((scriptsDir + L"*.pex").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if(find == INVALID_HANDLE_VALUE) { return; }
        do
        {
            const std::size_t length = std::wcslen(found.cFileName);
            if((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || length < 5 || _wcsicmp(found.cFileName + length - 4, L".pex") != 0) { continue; }
            std::string key;
            for(std::size_t i = 0; i < length - 4 && found.cFileName[i] < 128; ++i) { key += static_cast<char>(found.cFileName[i]); }
            if(key.size() == length - 4) { listing[Lower(key.c_str())] = StampOf(found.nFileSizeHigh, found.nFileSizeLow, found.ftLastWriteTime); }
        } while(FindNextFileW(find, &found));
        FindClose(find);
    }

    // Keeps the entries whose file the listing still shows unchanged. A cut-off file: what was read whole.
    void ReadCacheFile(std::uint32_t& a_kept, std::uint32_t& a_dropped)
    {
        FILE* file = _wfopen(cachePath.c_str(), L"rb");
        if(!file) { return; }
        const auto fileSize = static_cast<std::uint64_t>(_filelengthi64(_fileno(file)));
        const auto get = [&](void* a_to, std::size_t a_count) { return std::fread(a_to, 1, a_count, file) == a_count; };
        char magic[sizeof(kMagic)];
        std::uint32_t count = 0;
        if(get(magic, sizeof(magic)) && std::memcmp(magic, kMagic, sizeof(magic)) == 0 && get(&count, sizeof(count)))
        {
            for(std::uint32_t i = 0; i < count; ++i)
            {
                std::uint16_t keyLength = 0, pathLength = 0;
                std::uint32_t byteCount = 0;
                std::string key;
                Entry entry;
                if(!get(&keyLength, sizeof(keyLength))) { break; }
                key.resize(keyLength);
                if(!get(key.data(), keyLength) || !get(&entry.listed, sizeof(Stamp)) || !get(&entry.actual, sizeof(Stamp)) || !get(&pathLength, sizeof(pathLength))) { break; }
                entry.relPath.resize(pathLength);
                if(!get(entry.relPath.data(), pathLength) || !get(&byteCount, sizeof(byteCount)) || byteCount > fileSize) { break; }
                entry.bytes.resize(byteCount);
                if(!get(entry.bytes.data(), byteCount)) { break; }
                const auto listed = listing.find(key);
                if(listed != listing.end() && listed->second == entry.listed) { cache.emplace(std::move(key), std::move(entry)); ++a_kept; }
                else { ++a_dropped; }
            }
        }
        std::fclose(file);
    }

    // Beside the final name, then swapped in: a crash while writing leaves the old cache whole.
    bool WriteCacheFile()
    {
        const std::wstring tempPath = cachePath + L".tmp";
        FILE* file = _wfopen(tempPath.c_str(), L"wb");
        if(!file) { return false; }
        std::uint32_t count = 0;
        std::uint64_t total = 0;
        {
            std::shared_lock lock(cacheLock);
            const auto written = [](const std::pair<const std::string, Entry>& a_each) { return !a_each.second.dead && a_each.first.size() <= UINT16_MAX && a_each.second.relPath.size() <= UINT16_MAX; };
            for(const auto& each : cache) { count += written(each) ? 1 : 0; }
            std::fwrite(kMagic, 1, sizeof(kMagic), file);
            std::fwrite(&count, sizeof(count), 1, file);
            for(const auto& each : cache)
            {
                if(!written(each)) { continue; }
                const auto& [key, entry] = each;
                const auto keyLength = static_cast<std::uint16_t>(key.size()), pathLength = static_cast<std::uint16_t>(entry.relPath.size());
                const auto byteCount = static_cast<std::uint32_t>(entry.bytes.size());
                std::fwrite(&keyLength, sizeof(keyLength), 1, file);
                std::fwrite(key.data(), 1, keyLength, file);
                std::fwrite(&entry.listed, sizeof(Stamp), 1, file);
                std::fwrite(&entry.actual, sizeof(Stamp), 1, file);
                std::fwrite(&pathLength, sizeof(pathLength), 1, file);
                std::fwrite(entry.relPath.data(), 1, pathLength, file);
                std::fwrite(&byteCount, sizeof(byteCount), 1, file);
                std::fwrite(entry.bytes.data(), 1, byteCount, file);
                total += byteCount;
            }
        }
        const bool whole = !std::ferror(file);
        const bool done = std::fclose(file) == 0 && whole && MoveFileExW(tempPath.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING);
        if(done) { Log("cache written: %u script(s), %.1f MB. This session so far: %u open(s) served from the cache, %u script(s) read by the game and added", count, total / 1048576.0, servedCount.load(), addedCount.load()); }
        else { Log("cache NOT written (%ls)", cachePath.c_str()); }
        return done;
    }

    void Prepare()
    {
        const ULONGLONG started = GetTickCount64();
        std::uint32_t kept = 0, dropped = 0;
        List();
        ReadCacheFile(kept, dropped);
        Log("%zu loose script(s) listed, %u cached script(s) usable, %u dropped (file changed or gone), %llu ms", listing.size(), kept, dropped, GetTickCount64() - started);
    }

    // Asks every cached file itself; the ones the listing was wrong about are no longer served. Returns how many.
    std::uint32_t CheckAgainstFiles()
    {
        std::vector<std::pair<std::string, Stamp>> all;
        {
            std::shared_lock lock(cacheLock);
            for(const auto& [key, entry] : cache) { all.emplace_back(key, entry.actual); }
        }
        std::uint32_t changed = 0;
        for(const auto& [key, actual] : all)
        {
            if(ActualStamp(key) == actual) { continue; }
            std::unique_lock lock(cacheLock);
            cache[key].dead = true;
            dirty = true;
            ++changed;
            Log("%s.pex changed on disk and the folder listing did not show it: if the game already loaded it this session, it got the OLD version. Restart the game to load the new one.", key.c_str());
        }
        return changed;
    }

    const Entry* Find(const std::string& a_key)
    {
        std::shared_lock lock(cacheLock);
        const auto it = cache.find(a_key);
        return it != cache.end() && !it->second.dead ? &it->second : nullptr;
    }

    const Entry* Serving(Store* a_store)
    {
        std::shared_lock lock(servingLock);
        const auto it = serving.find(a_store);
        return it != serving.end() ? it->second : nullptr;
    }

    bool Open(Store* a_store, const char* a_name)
    {
        if(a_store->hasOpenFile || !a_name) { return orig.open(a_store, a_name); }
        if(prepared.valid()) { prepared.wait(); }
        const std::string key = Lower(a_name);
        const auto listed = listing.find(key);
        if(listed == listing.end()) { return orig.open(a_store, a_name); }   // in an archive, or missing
        lastOpen = GetTickCount64();

        const Entry* entry = Find(key);
        if(entry) { ++servedCount; }
        else
        {
            // The game fetches it its own way once; what it read is what is kept.
            if(!orig.open(a_store, a_name)) { return false; }
            Entry fresh{ listed->second, ActualStamp(key), a_store->relPath ? a_store->relPath : "", {}, false };
            fresh.bytes.resize(orig.getSize(a_store));
            const bool whole = fresh.bytes.empty() || orig.read(a_store, static_cast<std::uint32_t>(fresh.bytes.size()), fresh.bytes.data()) == 0;
            orig.close(a_store);
            if(!whole) { return orig.open(a_store, a_name); }
            std::unique_lock lock(cacheLock);
            entry = &(cache[key] = std::move(fresh));
            dirty = true;
            ++addedCount;
        }
        setRelPath(a_store, entry->relPath.c_str());
        a_store->position = 0;
        a_store->hasOpenFile = a_store->fileIsGood = true;
        std::unique_lock lock(servingLock);
        serving[a_store] = entry;
        return true;
    }

    void Close(Store* a_store)
    {
        {
            std::unique_lock lock(servingLock);
            if(serving.erase(a_store) == 0) { lock.unlock(); return orig.close(a_store); }
        }
        setRelPath(a_store, "");
        a_store->hasOpenFile = false;
    }

    // The four below mirror the game's functions (read from the 1.6.1170 code), with the kept bytes as the stream.
    bool AtEnd(Store* a_store)
    {
        const Entry* entry = Serving(a_store);
        return entry ? a_store->position == entry->bytes.size() : orig.atEnd(a_store);
    }

    std::uint64_t GetSize(Store* a_store)
    {
        const Entry* entry = Serving(a_store);
        return entry ? entry->bytes.size() : orig.getSize(a_store);
    }

    std::uint64_t GetPosition(Store* a_store)
    {
        return Serving(a_store) ? static_cast<std::uint32_t>(a_store->position) : orig.getPosition(a_store);
    }

    std::uint32_t Seek(Store* a_store, std::int32_t a_offset, std::int32_t a_mode)
    {
        const Entry* entry = Serving(a_store);
        if(!entry) { return orig.seek(a_store, a_offset, a_mode); }
        const auto size = static_cast<std::int64_t>(entry->bytes.size()), position = static_cast<std::int64_t>(a_store->position);
        if(position == size) { return 1; }                               // the game's refuses at the end too
        const std::int64_t target = (a_mode == 0 ? 0 : a_mode == 2 ? size : position) + a_offset;   // set, end, else current
        if(target < 0 || target > size) { return 1; }
        a_store->position = static_cast<std::uint64_t>(target);
        return 0;
    }

    std::uint32_t Read(Store* a_store, std::uint32_t a_count, void* a_to)
    {
        const Entry* entry = Serving(a_store);
        if(!entry) { return orig.read(a_store, a_count, a_to); }
        if(a_count == 0) { return 0; }
        std::memset(a_to, 0, a_count);
        const std::uint64_t left = entry->bytes.size() - a_store->position, taken = left < a_count ? left : a_count;
        std::memcpy(a_to, entry->bytes.data() + a_store->position, taken);
        a_store->position += taken;
        return taken == a_count ? 0 : 1;
    }
}

#ifdef SELFTEST
// build.bat runs this before it builds the plugin.
#include <cassert>
#include <filesystem>
#include <fstream>
namespace fs = std::filesystem;

static int gameOpens = 0;
static std::unordered_map<Store*, std::string> gameStreams;
static std::unordered_map<std::string, std::string> archive{ { "InArchive", "from the archive" } };

static bool GameOpen(Store* s, const char* name)
{
    ++gameOpens;
    std::string text;
    std::ifstream file(fs::path(scriptsDir) / (std::string(name) + ".pex"), std::ios::binary);
    if(file) { text.assign(std::istreambuf_iterator<char>(file), {}); }
    else if(archive.count(name)) { text = archive[name]; }
    else { s->fileIsGood = false; return false; }
    gameStreams[s] = text;
    setRelPath(s, (std::string("scripts/") + name + ".pex").c_str());
    s->position = 0;
    s->hasOpenFile = s->fileIsGood = true;
    return true;
}
static void GameClose(Store* s) { gameStreams.erase(s); s->hasOpenFile = false; }
static std::uint64_t GameSize(Store* s) { return gameStreams[s].size(); }
static std::uint64_t GamePosition(Store* s) { return s->position; }
static bool GameAtEnd(Store* s) { return s->position == gameStreams[s].size(); }
static std::uint32_t GameSeek(Store*, std::int32_t, std::int32_t) { return 1; }
static std::uint32_t GameRead(Store* s, std::uint32_t count, void* to)
{
    const std::string& text = gameStreams[s];
    if(s->position + count > text.size()) { return 1; }
    std::memcpy(to, text.data() + s->position, count);
    s->position += count;
    return 0;
}
static void TestSetRelPath(Store* s, const char* text) { static std::unordered_map<Store*, std::string> kept; s->relPath = (kept[s] = text).c_str(); }

static void Put(const std::string& name, const std::string& text) { std::ofstream(fs::path(scriptsDir) / name, std::ios::binary) << text; }
static void Restart() { listing.clear(); cache.clear(); serving.clear(); Prepare(); }
static std::string Whole(Store& s, const char* name)
{
    assert(Open(&s, name));
    std::string text(GetSize(&s), '?');
    assert(text.empty() || Read(&s, static_cast<std::uint32_t>(text.size()), text.data()) == 0);
    Close(&s);
    return text;
}

int main()
{
    const fs::path root = fs::temp_directory_path() / "scriptcache_selftest";
    fs::remove_all(root);
    fs::create_directories(root / "Scripts");
    scriptsDir = (root / "Scripts").wstring() + L"\\";
    cachePath = (root / "ScriptCache.bin").wstring();
    orig = { GameSize, GamePosition, GameSeek, GameRead, GameOpen, GameClose, GameAtEnd };
    setRelPath = TestSetRelPath;
    Put("Alpha.pex", "0123456789");
    Put("beta.PEX", "beta");
    Put("empty.pex", "");
    Put("notes.txt", "not a script");

    Restart();
    assert(listing.size() == 3);
    Store s{};

    // First open: the game reads it once, then the store is served from the kept bytes, like the game's own.
    assert(Open(&s, "ALPHA") && gameOpens == 1 && gameStreams.empty() && s.hasOpenFile && s.fileIsGood);
    assert(std::string(s.relPath) == "scripts/ALPHA.pex" && GetSize(&s) == 10 && GetPosition(&s) == 0 && !AtEnd(&s));
    char buffer[8];
    assert(Read(&s, 4, buffer) == 0 && std::memcmp(buffer, "0123", 4) == 0 && GetPosition(&s) == 4);
    assert(Seek(&s, 2, 0) == 0 && Seek(&s, 5, 1) == 0 && GetPosition(&s) == 7 && Seek(&s, -2, 2) == 0 && GetPosition(&s) == 8);
    assert(Seek(&s, 3, 1) == 1 && Seek(&s, -9, 1) == 1 && GetPosition(&s) == 8);       // outside the file: refused, not moved
    assert(Read(&s, 5, buffer) == 1 && std::memcmp(buffer, "89\0\0\0", 5) == 0 && AtEnd(&s));   // short read: zero filled, an error
    assert(Seek(&s, 0, 0) == 1 && Read(&s, 1, buffer) == 1 && Read(&s, 0, buffer) == 0);
    Close(&s);
    assert(!s.hasOpenFile && std::string(s.relPath).empty() && !Serving(&s));

    assert(Whole(s, "alpha") == "0123456789" && gameOpens == 1);                      // again: no file opened
    assert(Whole(s, "empty").empty() && Whole(s, "Beta") == "beta" && gameOpens == 3);

    // Not a loose file: all the game's own.
    assert(Open(&s, "InArchive") && gameOpens == 4 && !Serving(&s) && GetSize(&s) == 16);
    Close(&s);
    assert(!Open(&s, "Missing") && gameOpens == 5 && !s.hasOpenFile);

    // Next start: from the cache file.
    assert(WriteCacheFile());
    Restart();
    assert(cache.size() == 3 && Whole(s, "Alpha") == "0123456789" && std::string(s.relPath).empty() && gameOpens == 5);
    assert(Open(&s, "alpha") && std::string(s.relPath) == "scripts/ALPHA.pex");       // the path the game gave is kept too
    Close(&s);

    // A changed file is read again, a removed one is forgotten, a new one is picked up.
    Put("Alpha.pex", "changed!");
    fs::remove(fs::path(scriptsDir) / "beta.PEX");
    Put("gamma.pex", "gamma");
    Restart();
    assert(cache.size() == 1 && Whole(s, "alpha") == "changed!" && Whole(s, "gamma") == "gamma" && gameOpens == 7);
    assert(!Open(&s, "beta") && gameOpens == 8);
    assert(WriteCacheFile());

    // The listing missed a change (hard link): the background check stops the entry being served.
    Restart();
    assert(cache.size() == 3 && CheckAgainstFiles() == 0);
    Put("gamma.pex", "gamma, edited");
    assert(CheckAgainstFiles() == 1 && Whole(s, "gamma") == "gamma, edited" && gameOpens == 9);
    assert(WriteCacheFile());

    // A cut-off cache file: what is whole is used, nothing crashes, the rest is read again.
    fs::resize_file(cachePath, fs::file_size(cachePath) - 3);
    Restart();
    assert(cache.size() == 2);
    assert(Whole(s, "alpha") == "changed!" && Whole(s, "gamma") == "gamma, edited" && Whole(s, "empty").empty());
    std::ofstream(cachePath, std::ios::binary) << "garbage";
    Restart();
    assert(cache.empty() && Whole(s, "alpha") == "changed!");

    fs::remove_all(root);
    std::puts("ScriptCache selftest OK");
}
#else

namespace
{
    constexpr std::uintptr_t kStoreVtable = 0x190E0A8;                                  // id 216811
    constexpr std::uintptr_t kStringCtor = 0xCEC5D0, kStringDtor = 0xCEC740, kStringAssign = 0xCEC820;   // ids 69161 (from const char*; 69162 at +CEC680 is the copy), 69164, 69166
    struct Slot { int index; std::uintptr_t game; void* ours; void* original; };

    std::uintptr_t base = 0;

    // Store::relPath is a BSFixedString: set the way the game's Open does (temporary, assign, release).
    void GameSetRelPath(Store* a_store, const char* a_text)
    {
        void* temp = nullptr;
        reinterpret_cast<void (*)(void**, const char*)>(base + kStringCtor)(&temp, a_text);
        reinterpret_cast<void (*)(const char**, void**)>(base + kStringAssign)(&a_store->relPath, &temp);
        reinterpret_cast<void (*)(void**)>(base + kStringDtor)(&temp);
    }

    void Worker()
    {
        prepared.wait();
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);            // low I/O priority: the game's reads go first
        const ULONGLONG started = GetTickCount64();
        const std::uint32_t changed = CheckAgainstFiles();
        Log("cached scripts checked against the files themselves: %u changed without the listing showing it, %llu ms", changed, GetTickCount64() - started);
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);              // the write below holds a lock the game's thread may want
        for(;;)
        {
            Sleep(5000);
            if(dirty && GetTickCount64() - lastOpen > 5000) { dirty = false; WriteCacheFile(); }
        }
    }
}

extern "C"
{
    // SKSE64 2.1+ plugin declaration (PluginAPI.h). No version independence: exactly 1.6.1170.
    struct SKSEPluginVersionData
    {
        std::uint32_t dataVersion, pluginVersion;
        char name[256], author[256], supportEmail[252];
        std::uint32_t versionIndependenceEx, versionIndependence, compatibleVersions[16], seVersionRequired;
    };
    constexpr std::uint32_t kRuntime_1_6_1170 = (1u << 24) | (6u << 16) | (1170u << 4);
    __declspec(dllexport) extern const SKSEPluginVersionData SKSEPlugin_Version = { 1, 1, "ScriptCache", "local", "", 0, 0, { kRuntime_1_6_1170, 0 }, 0 };

    struct SKSEInterface { std::uint32_t skseVersion, runtimeVersion; };

    __declspec(dllexport) bool SKSEPlugin_Load(const SKSEInterface* a_skse)
    {
        PWSTR documents = nullptr;                                                      // follows a OneDrive-redirected Documents
        if(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)))
        {
            logFile = _wfsopen((std::wstring(documents) + L"\\My Games\\Skyrim Special Edition\\SKSE\\ScriptCache.log").c_str(), L"w", _SH_DENYWR);
        }
        CoTaskMemFree(documents);

        base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        Slot slots[] = {
            { 1, 0x9B7560, &GetSize, nullptr }, { 2, 0x9B75A0, &GetPosition, nullptr }, { 3, 0x9B75E0, &Seek, nullptr }, { 4, 0x9B7680, &Read, nullptr },
            { 6, 0x9B71F0, &Open, nullptr },    { 7, 0x9B73D0, &Close, nullptr },       { 11, 0x9B7510, &AtEnd, nullptr },
        };
        auto** table = reinterpret_cast<void**>(base + kStoreVtable);
        bool known = a_skse->runtimeVersion == kRuntime_1_6_1170;
        for(Slot& slot : slots)
        {
            slot.original = known ? table[slot.index] : nullptr;
            known = known && reinterpret_cast<std::uintptr_t>(slot.original) == base + slot.game;
        }
        if(!known)
        {
            Log("not installed: this is not the SkyrimSE.exe 1.6.1170 this was written against, or another plugin already replaced the script store's functions");
            return true;
        }
        orig = { reinterpret_cast<decltype(orig.getSize)>(slots[0].original), reinterpret_cast<decltype(orig.getPosition)>(slots[1].original),
                 reinterpret_cast<decltype(orig.seek)>(slots[2].original),    reinterpret_cast<decltype(orig.read)>(slots[3].original),
                 reinterpret_cast<decltype(orig.open)>(slots[4].original),    reinterpret_cast<decltype(orig.close)>(slots[5].original),
                 reinterpret_cast<decltype(orig.atEnd)>(slots[6].original) };
        setRelPath = GameSetRelPath;

        DWORD protection = 0;
        if(!VirtualProtect(table, 12 * sizeof(void*), PAGE_READWRITE, &protection))
        {
            Log("not installed: the script store's table could not be made writable");
            return true;
        }
        prepared = std::async(std::launch::async, Prepare).share();                     // the listing and the cache file load while the game starts
        for(const Slot& slot : slots) { table[slot.index] = slot.ours; }
        VirtualProtect(table, 12 * sizeof(void*), protection, &protection);
        std::thread(Worker).detach();
        Log("installed: loose scripts are read by the game once, then served from %ls", cachePath.c_str());
        return true;
    }
}
#endif
