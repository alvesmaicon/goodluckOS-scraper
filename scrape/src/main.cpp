// gl-scrape: names, descriptions, pictures and videos of the games in the ROM folders, from
// ScreenScraper, written to each folder's gamelist.xml (and gamelist.<language>.xml), with each picture
// as the game's icon too; those of the Games tab go to the ports folder's. The Scraper app runs it; it
// also runs from a shell.
#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "credentials.h"   // written at build time by credentials.sh
#include "fetch.h"
#include "gamelist.h"
#include "games.h"
#include "json.h"
#include "roms.h"
#include "screenscraper.h"
#include "systems.h"

// The software's ScreenScraper credentials, kept out of the binary's plain strings
template <size_t N> struct Hidden { unsigned char b[N]; };
template <size_t N> constexpr Hidden<N> hide(const unsigned char (&s)[N]) {
    Hidden<N> h{};
    for (size_t i = 0; i < N; ++i) h.b[i] = (unsigned char)(s[i] ^ (0xA5 + 7 * i));
    return h;
}
template <size_t N> static std::string reveal(const Hidden<N>& h) {
    std::string s;
    for (size_t i = 0; i + 1 < N; ++i) s += (char)(h.b[i] ^ (unsigned char)(0xA5 + 7 * i));
    return s;
}
static constexpr unsigned char kDevIdBytes[] = {SS_DEVID_BYTES 0};
static constexpr unsigned char kDevPasswordBytes[] = {SS_DEVPASSWORD_BYTES 0};
static constexpr auto kDevId = hide(kDevIdBytes);
static constexpr auto kDevPassword = hide(kDevPasswordBytes);

static const char* kHome = "/home/player";

struct Options {
    std::string config = std::string(kHome) + "/.config/gl-scrape/settings";
    std::string cache = std::string(kHome) + "/.cache/gl-scrape";
    std::string status;
    // Puppy's apps files: their tabs' folders are the ones scraped
    std::vector<std::string> apps = {"/usr/share/puppy/apps.puppy", std::string(kHome) + "/apps.puppy",
                                     std::string(kHome) + "/.local/share/applications"};
    std::string installed = std::string(kHome) + "/apps";      // the App Installer's apps, with Games entries
    std::string ports = std::string(kHome) + "/ports";         // the Games tab's gamelist and media
    std::vector<std::string> folders;   // only these (default: all but skip)
    std::set<std::string> skip;
    std::string lang = "en";
    std::string image = "mixrbv2";      // ScreenScraper's media type, or none
    std::string region = "auto";
    bool video = false, all = false;
    int width = 400, height = 300;
    std::string user, password;
};

static volatile sig_atomic_t stopping = 0;
static void onSignal(int) { stopping = 1; }

static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    for (size_t p = 0; p <= s.size();) {
        size_t q = s.find(sep, p);
        if (q == std::string::npos) q = s.size();
        if (q > p) out.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    return out;
}

static bool exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

static void makeDirs(const std::string& path) {
    for (size_t p = 1; p <= path.size(); ++p)
        if (p == path.size() || path[p] == '/') mkdir(path.substr(0, p).c_str(), 0755);
}

// The settings file System Settings writes: key=value lines
static void readSettings(Options& o) {
    std::ifstream in(o.config);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == '#') continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "user") o.user = v;
        else if (k == "password") o.password = v;
        else if (k == "image") o.image = v;
        else if (k == "video") o.video = v == "1";
        else if (k == "region") o.region = v;
        else if (k == "games") o.all = v == "all";
        else if (k == "skip") for (const std::string& f : split(v, ',')) o.skip.insert(f);
    }
}

// --- progress, for System Settings ---------------------------------------------------------------

struct Progress {
    std::string state = "running", message, detail, system, game, requests;
    int step = 0, steps = 0, index = 0, total = 0, found = 0, notFound = 0, failed = 0, skipped = 0;
    int done = 0, games = 0;    // over every folder of the run
};

static void report(const Options& o, const Progress& p) {
    if (o.status.empty()) return;
    const std::string tmp = o.status + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "state=%s\npid=%d\nmessage=%s\ndetail=%s\nsystem=%s\nstep=%d\nsteps=%d\nindex=%d\ntotal=%d\n"
               "done=%d\ngames=%d\ngame=%s\nfound=%d\nnotfound=%d\nfailed=%d\nskipped=%d\nrequests=%s\n",
            p.state.c_str(), (int)getpid(), p.message.c_str(), p.detail.c_str(), p.system.c_str(), p.step, p.steps,
            p.index, p.total, p.done, p.games, p.game.c_str(), p.found, p.notFound, p.failed, p.skipped, p.requests.c_str());
    fclose(f);
    rename(tmp.c_str(), o.status.c_str());
}

static int finish(const Options& o, Progress& p, const std::string& state, const std::string& message, int code) {
    p.state = state;
    p.message = message;
    report(o, p);
    if (!message.empty()) fprintf(stderr, "%s%s%s\n", message.c_str(), p.detail.empty() ? "" : ": ", p.detail.c_str());
    return code;
}

// --- choosing from a record ----------------------------------------------------------------------

static bool latin(const std::string& s) {
    // CJK, kana and hangul start with 0xE3-0xED in UTF-8: the interface fonts don't have them
    for (unsigned char c : s)
        if (c >= 0xE3 && c <= 0xED) return false;
    return true;
}

static std::string pick(const Json& byRegion, const std::vector<std::string>& order, bool latinOnly = false) {
    for (const std::string& r : order) {
        const std::string& t = byRegion[r].text;
        if (!t.empty() && (!latinOnly || latin(t))) return t;
    }
    for (const auto& f : byRegion.fields)
        if (!f.second.text.empty() && (!latinOnly || latin(f.second.text))) return f.second.text;
    return "";
}

// ScreenScraper's dates are 1991-08-23, 1991-08 or 1991; EmulationStation's 19910823T000000
static std::string esDate(const std::string& d) {
    if (d.size() < 4) return "";
    std::string out = d.substr(0, 4);
    out += d.size() >= 7 ? d.substr(5, 2) : "01";
    out += d.size() >= 10 ? d.substr(8, 2) : "01";
    return out + "T000000";
}

static std::string esRating(const std::string& outOf20) {
    if (outOf20.empty()) return "";
    char b[16];
    snprintf(b, sizeof(b), "%g", std::min(20, std::max(0, atoi(outOf20.c_str()))) / 20.0);
    return b;
}

// The media of one of these types, in the regions' order
static const Json* media(const Json& rec, const std::vector<std::string>& types, const std::vector<std::string>& regions) {
    for (const std::string& t : types) {
        const Json* any = nullptr;
        for (const std::string& r : regions)
            for (const Json& m : rec["medias"].items)
                if (m["type"].text == t && m["region"].text == r) return &m;
        for (const Json& m : rec["medias"].items)
            if (m["type"].text == t && !any) any = &m;
        if (any) return any;
    }
    return nullptr;
}

static std::vector<std::string> imageTypes(const std::string& image) {
    if (image == "box-2D") return {"box-2D", "box-3D", "ss"};
    if (image == "box-3D") return {"box-3D", "box-2D", "ss"};
    if (image == "ss") return {"ss", "sstitle", "box-2D"};
    if (image == "sstitle") return {"sstitle", "ss", "box-2D"};
    if (image == "wheel") return {"wheel-hd", "wheel", "box-2D"};
    return {"mixrbv2", "mixrbv1", "box-2D", "ss"};
}

// ScreenScraper's texts keep some HTML entities (&quot;, &#039;): as plain text, which the gamelist escapes
static std::string plain(const std::string& s) {
    static const std::pair<const char*, unsigned> kNamed[] = {{"quot", '"'}, {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"apos", '\''}, {"nbsp", 0xA0}};
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const size_t semi = s[i] == '&' ? s.find(';', i) : std::string::npos;
        unsigned cp = 0;
        if (semi != std::string::npos && semi - i <= 8) {
            const std::string e = s.substr(i + 1, semi - i - 1);
            if (e.size() > 1 && e[0] == '#') cp = (unsigned)strtoul(e.c_str() + 1 + (e[1] == 'x'), nullptr, e[1] == 'x' ? 16 : 10);
            for (const auto& [name, c] : kNamed)
                if (e == name) cp = c;
        }
        if (!cp || cp > 0x10FFFF) {
            out += s[i++];
            continue;
        }
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) out += {(char)(0xC0 | cp >> 6), (char)(0x80 | (cp & 0x3F))};
        else if (cp < 0x10000) out += {(char)(0xE0 | cp >> 12), (char)(0x80 | (cp >> 6 & 0x3F)), (char)(0x80 | (cp & 0x3F))};
        else out += {(char)(0xF0 | cp >> 18), (char)(0x80 | (cp >> 12 & 0x3F)), (char)(0x80 | (cp >> 6 & 0x3F)), (char)(0x80 | (cp & 0x3F))};
        i = semi + 1;
    }
    return out;
}

// The language's region, for names (pt -> br)
static std::string langRegion(const std::string& lang) {
    if (lang == "pt") return "br";
    if (lang == "es") return "sp";
    return lang;
}

// --- one system -----------------------------------------------------------------------------------

// Files a .cue or .m3u points to are parts of another entry, not games
static std::set<std::string> referenced(const std::string& dir, const std::vector<std::string>& files) {
    std::set<std::string> out;
    for (const std::string& f : files) {
        const std::string ext = f.size() > 4 ? f.substr(f.size() - 4) : "";
        if (ext != ".cue" && ext != ".m3u" && ext != ".CUE" && ext != ".M3U") continue;
        std::ifstream in(dir + "/" + f);
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (ext == ".cue" || ext == ".CUE") {
                const size_t a = line.find('"'), b = line.rfind('"');
                if (line.find("FILE") != std::string::npos && a != std::string::npos && b > a) out.insert(line.substr(a + 1, b - a - 1));
            } else if (!line.empty() && line[0] != '#') {
                out.insert(line.substr(line.find_last_of('/') + 1));
            }
        }
    }
    return out;
}

struct Folder : RomDir {
    int system;     // ScreenScraper's
    std::vector<std::string> roms;
};

// The folders with games; with the systems known, only those ScreenScraper has
static std::vector<Folder> folders(const Options& o, const Systems& systems, bool withSkipped = false) {
    std::vector<Folder> out;
    for (const RomDir& d : romDirs(o.apps)) {
        if (!o.folders.empty() && std::find(o.folders.begin(), o.folders.end(), d.folder) == o.folders.end()) continue;
        if (!withSkipped && o.skip.count(d.folder)) continue;
        Folder f{d, systems.find(d), {}};
        if (!systems.empty() && !f.system) continue;
        std::vector<std::string> files = romFiles(f.dir, f.exts);
        const std::set<std::string> parts = referenced(f.dir, files);
        for (const std::string& r : files)
            if (!parts.count(r)) f.roms.push_back(r);
        if (!f.roms.empty()) out.push_back(std::move(f));
    }
    return out;
}

// The Games tab, as a folder whose "ROMs" are the entries' names; "games" in the settings' skip
static const char* kGames = "games";

static Folder gamesFolder(const Options& o, std::map<std::string, std::string>& ids) {
    Folder f{RomDir{o.ports, kGames, "Games", {}, {}, {}}, 0, {}};
    for (const NativeGame& g : nativeGames(o.apps, o.installed)) {
        f.roms.push_back(g.name);
        ids[g.name] = g.id;
    }
    return f;
}

static bool fileThere(const std::string& dir, const std::string& rel) {
    if (rel.empty()) return false;
    const std::string p = rel.compare(0, 2, "./") == 0 ? rel.substr(2) : rel;
    return exists(p[0] == '/' ? p : dir + "/" + p);
}

// What this run would still add to the game
static bool needed(const Options& o, const Folder& f, const Gamelist& main, const Gamelist& local, const std::string& rom) {
    if (o.all || !main.has(rom)) return true;
    if (main.get(rom, "name").empty() || main.get(rom, "desc").empty()) return true;
    if (o.image != "none" && !fileThere(f.dir, main.get(rom, "image"))) return true;
    if (o.video && !fileThere(f.dir, main.get(rom, "video"))) return true;
    return o.lang != "en" && local.get(rom, "desc").empty();
}

// A name as a file name on HOME's FAT
static std::string fileName(std::string name) {
    for (char& c : name)
        if (strchr("\\/:*?\"<>|", c)) c = '_';
    return name;
}

// By name and size, so a disc image is only read through (its CRC) the first time
static std::string cacheKey(const std::string& rom, uint64_t size) {
    return fileName(stem(rom)) + "-" + std::to_string(size) + ".json";
}

static bool readFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

static void writeFile(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "wb")) {
        const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
        if (fclose(f) == 0 && ok) rename(tmp.c_str(), path.c_str());
        else remove(tmp.c_str());
    }
}

// A path in the gamelist: relative to the ROM folder when it's inside it
static std::string relative(const std::string& dir, const std::string& path) {
    return path.compare(0, dir.size() + 1, dir + "/") == 0 ? "./" + path.substr(dir.size() + 1) : path;
}

// Downloads a media file next to the ROMs unless it's there; the gamelist's path for it. A ROM's picture goes
// where the launcher looks for its icon, icons/<name>.png, so a launcher that reads no gamelist shows it too,
// and an icon already there (png or jpg) is kept unless all is asked for.
static std::string fetchMedia(ScreenScraper& ss, const Options& o, const Folder& f, const Json* m, const char* sub,
                              const std::string& base, const std::string& now, bool picture, Progress& p) {
    if (!m) return "";
    std::string ext = (*m)["format"].text;
    if (ext.empty()) ext = picture ? "png" : "mp4";
    const bool icon = picture && f.folder != kGames;
    const std::string dir = icon ? f.icons : f.dir + "/media/" + sub;
    const std::string path = dir + "/" + base + "." + ext;
    const std::string rel = relative(f.dir, path);
    if (!o.all) {
        if (exists(path)) return rel;
        for (const char* e : {"png", "jpg", "jpeg"}) {
            const std::string own = dir + "/" + base + "." + e;
            if (icon && exists(own)) return relative(f.dir, own);
        }
        if (fileThere(f.dir, now)) return now;
    }
    makeDirs(dir);
    const std::string url = ss.mediaUrl((*m)["url"].text, picture ? o.width : 0, picture ? o.height : 0);
    for (int attempt = 0; attempt < 3; ++attempt) {
        const Fetched r = download(url, path, picture ? 60 : 300);
        if (r.status == 200) {
            // the old picture may be in another format, and launchers look for the png first
            for (const char* e : {"png", "jpg", "jpeg"})
                if (picture && o.all && strcasecmp(e, ext.c_str())) remove((dir + "/" + base + "." + e).c_str());
            return rel;
        }
        p.detail = r.status ? r.body.substr(0, r.body.find('\n')).substr(0, 160) : r.error;
        if (r.status != 429 && r.status < 500) break;
        sleep(5);
    }
    return "";
}

// A game's record: from the cache, unless it says unknown and is a week old, else from ask (again while
// ScreenScraper is busy or the network fails, three times), then cached. Ok, NotFound or why not
static Answer lookUp(const std::string& cached, const std::function<Answer(Json&)>& ask, Json& rec, Progress& p,
                     ScreenScraper& ss) {
    std::string text;
    struct stat st;
    if (readFile(cached, text) && Json::parse(text, rec) &&
        !(rec["notfound"].text == "true" && stat(cached.c_str(), &st) == 0 && time(nullptr) - st.st_mtime > 7 * 86400))
        return rec["notfound"].text == "true" ? Answer::NotFound : Answer::Ok;
    rec = Json();
    Answer a = Answer::Busy;
    for (int attempt = 0; attempt < 3 && (a == Answer::Busy || a == Answer::Network) && !stopping; ++attempt) {
        if (attempt) sleep(a == Answer::Busy ? 10 : 5);
        a = ask(rec);
    }
    p.detail = ss.detail;
    if (a == Answer::NotFound) writeFile(cached, "{\"notfound\":true}");
    if (a == Answer::Ok) writeFile(cached, rec.dump());
    return a;
}

// The record into the gamelists (main, and local in the interface's language), with the media named base
static void fill(ScreenScraper& ss, const Options& o, const Folder& f, Gamelist& main, Gamelist& local,
                 const std::string& key, const std::string& base, const std::string& region, const Json& rec, Progress& p) {
    // the regions to prefer for names, dates and pictures
    std::vector<std::string> regions;
    if (!region.empty()) regions.push_back(region);
    if (o.region == "auto" && o.lang == "pt") regions.push_back("br");
    for (const char* r : {"wor", "us", "eu", "ss", "jp"}) regions.push_back(r);

    std::string image, video;
    if (o.image != "none")
        image = fetchMedia(ss, o, f, media(rec, imageTypes(o.image), regions), "images", base, main.get(key, "image"), true, p);
    if (o.video)
        video = fetchMedia(ss, o, f, media(rec, {"video-normalized", "video"}, regions), "videos", base, main.get(key, "video"), false, p);

    const std::string date = esDate(pick(rec["dates"], regions));
    std::string desc = rec["synopsis"]["en"].text;
    if (desc.empty()) desc = pick(rec["synopsis"], {o.lang});
    std::string genre = rec["genre"]["en"].text;
    if (genre.empty()) genre = pick(rec["genre"], {o.lang});
    const std::string players = rec["players"].text;
    main.set(key, {{"name", plain(pick(rec["names"], regions, true))}, {"desc", plain(desc)}, {"image", image}, {"video", video},
                   {"releasedate", date}, {"developer", plain(rec["developer"].text)}, {"publisher", plain(rec["publisher"].text)},
                   {"genre", plain(genre)}, {"players", players}, {"rating", esRating(rec["rating"].text)}},
             o.all);
    if (o.lang != "en") {
        const std::string ownDesc = plain(rec["synopsis"][o.lang].text), ownGenre = plain(rec["genre"][o.lang].text);
        const std::string ownName = plain(rec["names"][langRegion(o.lang)].text);
        if (!ownDesc.empty() || !ownGenre.empty() || !ownName.empty())
            local.set(key, {{"name", ownName}, {"desc", ownDesc}, {"genre", ownGenre.empty() ? plain(genre) : ownGenre},
                            {"releasedate", date}, {"players", players}},
                      o.all);
    }
}

// A native game: by its id, else by name on the systems ports come from (PC Windows, PC DOS, Nintendo 64),
// then on all of them
static Answer findGame(ScreenScraper& ss, const NativeGame& g, Json& rec) {
    if (!g.id.empty()) return ss.gameById(g.id, rec);
    std::vector<Json> all, found;
    const Json* best = nullptr;
    for (int system : {138, 135, 14, 0}) {
        if (system == 0 && best) break;
        const Answer a = ss.search(g.name, system, found);
        if (a != Answer::Ok && a != Answer::NotFound) return a;
        all.insert(all.end(), found.begin(), found.end());
        best = chooseGame(all, g.name);
    }
    if (!best) return Answer::NotFound;
    rec = *best;
    return Answer::Ok;
}

// --- main -----------------------------------------------------------------------------------------

static void usage() {
    puts("usage: gl-scrape [options] [folder...]\n"
         "  Scrapes the ROM folders of the launcher's tabs from ScreenScraper into their gamelist.xml, each\n"
         "  folder as the system its name gives (gba, megadrive, mame, fbneo...), and the Games tab (the\n"
         "  folder \"games\") into the ports folder's, each entry by its SCREENSCRAPER= id or its name.\n"
         "  Options default to the settings file.\n"
         "  --check          the account's quota, nothing scraped\n"
         "  --systems        the folders with games: folder, name, games, complete\n"
         "  --all            every game, not only what's missing\n"
         "  --image TYPE     mixrbv2, box-2D, box-3D, ss, sstitle, wheel or none\n"
         "  --video          gameplay clips too (--no-video)\n"
         "  --region R       auto (the file name's tags), br, us, eu, jp or wor\n"
         "  --lang CODE      descriptions in this language too (gamelist.<code>.xml), e.g. pt\n"
         "  --size WxH       pictures' largest size (400x300)\n"
         "  --status FILE    progress as key=value lines, for System Settings\n"
         "  --config FILE    settings (/home/player/.config/gl-scrape/settings)\n"
         "  --apps A:B       Puppy's apps files or folders of them, whose tabs give the ROM folders\n"
         "  --installed DIR  the App Installer's apps, whose Games entries are scraped too (/home/player/apps)\n"
         "  --ports DIR      where the Games tab's gamelist and media go (/home/player/ports)\n"
         "  --cache DIR      answers already received, the systems too (/home/player/.cache/gl-scrape)\n"
         "SS_DEVID, SS_DEVPASSWORD, SS_USER and SS_PASSWORD in the environment replace the credentials.");
}

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--config") && i + 1 < argc) o.config = argv[++i];
    readSettings(o);
    bool check = false, list = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool more = i + 1 < argc;
        if (a == "--check") check = true;
        else if (a == "--systems") list = true;
        else if (a == "--all") o.all = true;
        else if (a == "--video") o.video = true;
        else if (a == "--no-video") o.video = false;
        else if (a == "--image" && more) o.image = argv[++i];
        else if (a == "--region" && more) o.region = argv[++i];
        else if (a == "--lang" && more) o.lang = std::string(argv[++i]).substr(0, 2);
        else if (a == "--status" && more) o.status = argv[++i];
        else if (a == "--config" && more) ++i;
        else if (a == "--cache" && more) o.cache = argv[++i];
        else if (a == "--apps" && more) o.apps = split(argv[++i], ':');
        else if (a == "--installed" && more) o.installed = argv[++i];
        else if (a == "--ports" && more) o.ports = argv[++i];
        else if (a == "--size" && more) sscanf(argv[++i], "%dx%d", &o.width, &o.height);
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (!a.empty() && a[0] != '-') o.folders.push_back(a);
        else { usage(); return 2; }
    }
    if (o.lang.empty()) o.lang = "en";

    // ScreenScraper's systems, from the cache until a run asks for them again
    const std::string systemsPath = o.cache + "/systems";
    Systems systems;
    systems.load(systemsPath);

    std::map<std::string, std::string> gameIds;
    const Folder games = gamesFolder(o, gameIds);
    const bool wanted = (o.folders.empty() || std::find(o.folders.begin(), o.folders.end(), kGames) != o.folders.end());
    if (list) {
        std::vector<Folder> all = folders(o, systems, true);
        if (wanted && !games.roms.empty()) all.push_back(games);
        for (const Folder& f : all) {
            Gamelist main, local;
            main.load(f.dir + "/gamelist.xml");
            if (o.lang != "en") local.load(f.dir + "/gamelist." + o.lang + ".xml");
            int complete = 0;
            for (const std::string& r : f.roms) complete += !needed(o, f, main, local, r);
            printf("%s\t%s\t%zu\t%d\n", f.folder.c_str(), f.tab.c_str(), f.roms.size(), complete);
        }
        return 0;
    }

    Account acc{reveal(kDevId), reveal(kDevPassword), o.user, o.password};
    for (auto [var, field] : {std::pair<const char*, std::string*>{"SS_DEVID", &acc.devId}, {"SS_DEVPASSWORD", &acc.devPassword},
                              {"SS_USER", &acc.user}, {"SS_PASSWORD", &acc.password}})
        if (const char* v = getenv(var)) *field = v;

    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    signal(SIGHUP, onSignal);
    Progress p;
    report(o, p);
    if (acc.devId.empty()) return finish(o, p, "error", "This build has no ScreenScraper developer credentials", 1);
    if (acc.user.empty() || acc.password.empty()) return finish(o, p, "error", "No ScreenScraper account", 1);

    ScreenScraper ss(acc);
    Quota q;
    Answer a = ss.userInfo(q);
    p.detail = ss.detail;
    if (a != Answer::Ok) return finish(o, p, "error", describe(a), 1);
    p.requests = std::to_string(q.today) + "/" + std::to_string(q.perDay);
    if (check) {
        printf("user=%s\nlevel=%d\nthreads=%d\nrequests=%d/%d\nper_minute=%d\nunknown=%d/%d\n", q.user.c_str(), q.level,
               q.threads, q.today, q.perDay, q.perMinute, q.unknownToday, q.unknownPerDay);
        p.game = q.user;
        return finish(o, p, "done", "", 0);
    }

    // asked again after a month: a system ScreenScraper adds gets its folder scraped
    struct stat st;
    if (systems.empty() || (stat(systemsPath.c_str(), &st) == 0 && time(nullptr) - st.st_mtime > 30 * 86400)) {
        Json answer;
        Systems fresh;
        a = ss.systemList(answer);
        if (a == Answer::Ok && fresh.fromList(answer)) {
            systems = fresh;
            makeDirs(o.cache);
            writeFile(systemsPath, systems.dump());
        } else if (systems.empty()) {
            p.detail = ss.detail;
            return finish(o, p, "error", describe(a == Answer::Ok ? Answer::Garbled : a), 1);
        }
    }

    std::vector<Folder> work = folders(o, systems);
    if (wanted && !games.roms.empty() && !o.skip.count(kGames)) work.push_back(games);
    p.steps = (int)work.size();
    for (const Folder& f : work) p.games += (int)f.roms.size();
    ss.counted = 0;     // ScreenScraper counts the games' requests, found or not
    int offline = 0;
    for (const Folder& f : work) {
        ++p.step;
        p.system = f.tab;
        p.total = (int)f.roms.size();
        p.index = 0;
        const bool native = f.folder == kGames && f.dir == o.ports;
        const std::string mainPath = f.dir + "/gamelist.xml", localPath = f.dir + "/gamelist." + o.lang + ".xml";
        Gamelist main, local;
        main.load(mainPath);
        if (o.lang != "en") local.load(localPath);
        const std::string cacheDir = o.cache + "/" + (native ? kGames : std::to_string(f.system));
        makeDirs(cacheDir);
        auto save = [&] {
            if (native) makeDirs(f.dir);
            main.save(mainPath);
            if (o.lang != "en") local.save(localPath);
        };

        for (const std::string& rom : f.roms) {
            if (stopping) break;
            ++p.index;
            ++p.done;
            p.game = native ? rom : stem(rom);
            if (!needed(o, f, main, local, rom)) {
                ++p.skipped;
                continue;
            }
            report(o, p);

            Json rec;
            Answer a;
            if (native) {
                const NativeGame g{rom, gameIds[rom]};
                a = lookUp(cacheDir + "/" + fileName(rom) + (g.id.empty() ? "" : "-" + fileName(g.id)) + ".json",
                           [&](Json& r) { return findGame(ss, g, r); }, rec, p, ss);
            } else {
                struct stat st;
                const std::string path = f.dir + "/" + rom;
                RomId id;
                bool read = false;
                a = lookUp(cacheDir + "/" + cacheKey(rom, stat(path.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0),
                           [&](Json& r) {
                               if (!read) id = identify(path), read = true;
                               return ss.gameInfo(f.system, rom, id, r);
                           },
                           rec, p, ss);
            }
            p.requests = std::to_string(q.today + ss.counted) + "/" + std::to_string(q.perDay);
            if (fatal(a) || (a == Answer::Network && ++offline >= 3)) {
                save();
                return finish(o, p, "error", describe(a), 1);
            }
            if (a == Answer::NotFound) {
                ++p.notFound;
                continue;
            }
            if (a != Answer::Ok) {
                ++p.failed;
                continue;
            }
            offline = 0;
            fill(ss, o, f, main, local, rom, fileName(native ? rom : stem(rom)),
                 o.region == "auto" ? (native ? "" : fileRegion(rom)) : o.region, rec, p);
            ++p.found;
            if (p.found % 10 == 0) save();
        }
        save();
        if (stopping) return finish(o, p, "stopped", "Stopped", 0);
    }
    p.game.clear();
    return finish(o, p, "done", "", 0);
}
