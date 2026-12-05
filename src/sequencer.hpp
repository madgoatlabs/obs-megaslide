// OBS Megaslide -- slideshow sequencer (header-only, no OBS dependencies).
//
// Walks an image directory tree and decides which image to show next, honoring
// the per-directory mode conventions (_cycle / _pick / _slide; ARCHIVE skipped)
// and preserving cursor position across rescans. Built on std::filesystem, with
// one small platform-guarded exception: resolving macOS Finder aliases. It has no
// OBS dependency, so it can be built and tested on its own.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>   // resolving Finder aliases (macOS only)
#endif

namespace mega {

namespace fs = std::filesystem;

// When true, _pick directories traverse in sorted order like _cycle, making a
// whole run reproducible (used for testing).
inline bool DETERMINISTIC = false;
inline std::mt19937 RNG{0};

enum class Mode { CYCLE, PICK, SLIDE };

// ---- small helpers ------------------------------------------------------

inline std::string to_lower(std::string s) {
    for (char &c : s) {
        c = (char)std::tolower((unsigned char)c);
    }
    return s;
}

inline bool ends_with(const std::string &s, const std::string &suf) {
    return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

inline Mode mode_of(const std::string &dirname) {
    auto pos = dirname.rfind('_');
    if (pos != std::string::npos) {
        std::string suf = to_lower(dirname.substr(pos + 1));
        if (suf == "cycle") return Mode::CYCLE;
        if (suf == "pick") return Mode::PICK;
        if (suf == "slide" || suf == "slides" || suf == "slideshow") return Mode::SLIDE;
    }
    return Mode::CYCLE;
}

inline bool is_archive(const std::string &name) {
    std::string n = to_lower(name);
    return n == "archive" || n == "_archive";
}

inline bool is_junk(const std::string &name) {
    if (!name.empty() && name[0] == '.') return true;
    static const std::unordered_set<std::string> junk = {
        "thumbs.db", "ehthumbs.db", "ehthumbs_vista.db",
        "desktop.ini", "$recycle.bin", "system volume information",
        "icon\r",
    };
    return junk.count(to_lower(name)) > 0;
}

inline bool is_image(const std::string &name) {
    auto pos = name.rfind('.');
    if (pos == std::string::npos) return false;
    static const std::unordered_set<std::string> exts = {
        ".png", ".jpg", ".jpeg", ".gif", ".bmp", ".tga", ".psd", ".jxr", ".webp",
    };
    return exts.count(to_lower(name.substr(pos))) > 0;
}

// A macOS alias file is a small regular file whose bookmark blob begins with
// "book" (modern) or contains "alis" (legacy). Cheap gate before resolving.
inline bool looks_like_alias(const std::string &path) {
    unsigned char head[8] = {0};
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    size_t n = std::fread(head, 1, sizeof(head), f);
    std::fclose(f);
    if (n >= 4 && head[0] == 'b' && head[1] == 'o' && head[2] == 'o' && head[3] == 'k') return true;
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (head[i] == 'a' && head[i + 1] == 'l' && head[i + 2] == 'i' && head[i + 3] == 's') return true;
    }
    return false;
}

// Resolve a macOS Finder alias file to its target path (empty if not resolvable).
// macOS only; a no-op everywhere else.
inline std::string resolve_alias(const std::string &path) {
#ifdef __APPLE__
    std::string out;
    CFStringRef cfpath = CFStringCreateWithCString(nullptr, path.c_str(), kCFStringEncodingUTF8);
    if (!cfpath) return out;
    CFURLRef url = CFURLCreateWithFileSystemPath(nullptr, cfpath, kCFURLPOSIXPathStyle, false);
    CFRelease(cfpath);
    if (!url) return out;
    CFDataRef bookmark = CFURLCreateBookmarkDataFromFile(nullptr, url, nullptr);
    CFRelease(url);
    if (!bookmark) return out;
    Boolean stale = false;
    CFURLRef target = CFURLCreateByResolvingBookmarkData(
        nullptr, bookmark,
        kCFBookmarkResolutionWithoutUIMask | kCFBookmarkResolutionWithoutMountingMask,
        nullptr, nullptr, &stale, nullptr);
    CFRelease(bookmark);
    if (!target) return out;
    char buf[4096];
    if (CFURLGetFileSystemRepresentation(target, true, (UInt8 *)buf, sizeof(buf))) out = buf;
    CFRelease(target);
    return out;
#else
    (void)path;
    return {};
#endif
}

// ---- number-aware, case-insensitive key (mirrors Python's natkey) -------

struct Tok {
    bool is_num;
    uint64_t num;
    std::string str;
};

inline std::vector<Tok> natkey(const std::string &raw) {
    std::string s = to_lower(raw);
    std::vector<Tok> out;
    size_t i = 0, n = s.size();
    while (true) {
        std::string nd;
        while (i < n && !std::isdigit((unsigned char)s[i])) nd += s[i++];
        out.push_back(Tok{false, 0, nd});
        if (i >= n) break;
        std::string d;
        while (i < n && std::isdigit((unsigned char)s[i])) d += s[i++];
        uint64_t v = 0;
        try { v = std::stoull(d); } catch (...) { v = UINT64_MAX; }
        out.push_back(Tok{true, v, ""});
        if (i >= n) {
            out.push_back(Tok{false, 0, ""});
            break;
        }
    }
    return out;
}

inline int natcmp(const std::string &a, const std::string &b) {
    auto ta = natkey(a), tb = natkey(b);
    size_t m = std::min(ta.size(), tb.size());
    for (size_t i = 0; i < m; ++i) {
        const Tok &x = ta[i], &y = tb[i];
        if (x.is_num && y.is_num) {
            if (x.num != y.num) return x.num < y.num ? -1 : 1;
        } else if (!x.is_num && !y.is_num) {
            if (x.str != y.str) return x.str < y.str ? -1 : 1;
        } else {
            return x.is_num ? -1 : 1;   // shouldn't happen (types align by position)
        }
    }
    if (ta.size() != tb.size()) return ta.size() < tb.size() ? -1 : 1;
    return 0;
}

// ---- the entry types ----------------------------------------------------

struct Entry {
    std::string name;
    virtual ~Entry() = default;
    virtual std::vector<std::string> next_slide() = 0;
};

struct Leaf : Entry {
    std::string path;
    int64_t mtime = 0;
    uint64_t size = 0;

    Leaf(std::string p, std::string nm) {
        path = std::move(p);
        name = std::move(nm);
        std::error_code ec;
        auto t = fs::last_write_time(path, ec);
        if (!ec) mtime = t.time_since_epoch().count();
        auto sz = fs::file_size(path, ec);
        if (!ec) size = sz;
    }
    bool changed_from(const Leaf &o) const { return mtime != o.mtime || size != o.size; }
    std::vector<std::string> next_slide() override { return {path}; }
};

struct Directory;

struct LinkRef : Entry {
    Directory *target;      // non-owning: the registry owns every node's lifetime,
                            // so a symlink cycle can't form a reference cycle here
    LinkRef(std::string nm, Directory *t) {
        name = std::move(nm);
        target = t;
    }
    std::vector<std::string> next_slide() override;
};

struct Directory : Entry {
    std::string path;                               // canonical path
    Mode mode = Mode::CYCLE;
    std::vector<std::shared_ptr<Entry>> entries;
    size_t cursor = 0;
    std::string cursor_name;
    std::vector<std::string> bag;                   // _pick: pending NAMES
    std::string last_name;                          // _pick: last shown (seam no-repeat)
    bool has_last = false;

    std::vector<std::string> next_slide() override {
        if (mode == Mode::SLIDE) return slide_all();
        if (mode == Mode::PICK && !DETERMINISTIC) return pick_one();
        return cycle_one();
    }

    std::vector<std::string> cycle_one() {
        size_t n = entries.size();
        if (n == 0) return {};
        size_t tried = 0;
        while (tried < n) {
            auto &e = entries[cursor];
            cursor_name = e->name;
            cursor = (cursor + 1) % n;
            ++tried;
            auto out = e->next_slide();
            if (!out.empty()) return out;
        }
        return {};
    }

    std::vector<std::string> pick_one() {
        size_t n = entries.size();
        if (n == 0) return {};
        std::unordered_map<std::string, Entry *> by_name;
        for (auto &e : entries) by_name[e->name] = e.get();
        size_t tried = 0;
        while (tried <= n) {
            if (bag.empty()) refill();
            if (bag.empty()) return {};
            std::string name = bag.back();
            bag.pop_back();
            ++tried;
            auto it = by_name.find(name);
            if (it == by_name.end()) continue;      // name vanished between rescans
            auto out = it->second->next_slide();
            if (!out.empty()) {
                last_name = name;
                has_last = true;
                return out;
            }
        }
        return {};
    }

    void refill() {
        bag.clear();
        for (auto &e : entries) bag.push_back(e->name);
        std::shuffle(bag.begin(), bag.end(), RNG);
        if (bag.size() > 1 && has_last && bag.back() == last_name) {
            std::swap(bag.back(), bag.front());
        }
    }

    std::vector<std::string> slide_all() {
        std::vector<std::string> out;
        for (auto &e : entries) {
            auto part = e->next_slide();
            out.insert(out.end(), part.begin(), part.end());
        }
        return out;
    }
};

inline std::vector<std::string> LinkRef::next_slide() { return target->next_slide(); }

// ---- rescan state transfer ---------------------------------------------

inline size_t anchor_index(const std::string &next_name, bool have_next,
                           const std::vector<std::shared_ptr<Entry>> &entries) {
    if (entries.empty()) return 0;
    if (have_next) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i]->name == next_name) return i;
        }
        for (size_t i = 0; i < entries.size(); ++i) {
            if (natcmp(entries[i]->name, next_name) >= 0) return i;
        }
    }
    return 0;
}

using Warnings = std::vector<std::string>;

inline void transfer_state(const Directory &old, Directory &neu, Warnings &warnings) {
    std::unordered_map<std::string, Entry *> old_by_name;
    for (auto &e : old.entries) old_by_name[e->name] = e.get();

    // content change (same name, new bytes) -> reload signal; never moves cursors
    for (auto &e : neu.entries) {
        if (auto *lf = dynamic_cast<Leaf *>(e.get())) {
            auto it = old_by_name.find(lf->name);
            if (it != old_by_name.end()) {
                if (auto *pl = dynamic_cast<Leaf *>(it->second)) {
                    if (lf->changed_from(*pl)) {
                        warnings.push_back("content changed, reload: " + neu.name + "/" + lf->name);
                    }
                }
            }
        }
    }

    std::vector<std::string> old_names, new_names;
    for (auto &e : old.entries) old_names.push_back(e->name);
    for (auto &e : neu.entries) new_names.push_back(e->name);
    neu.last_name = old.last_name;
    neu.has_last = old.has_last;

    if (old_names == new_names) {
        neu.cursor = neu.entries.empty() ? 0 : old.cursor % neu.entries.size();
        neu.cursor_name = old.cursor_name;
        neu.bag = old.bag;
        return;
    }

    warnings.push_back("'" + neu.name + "' contents changed (" +
                       std::to_string(old_names.size()) + " -> " +
                       std::to_string(new_names.size()) + "): re-anchoring in place");

    if (neu.mode == Mode::PICK) {
        std::unordered_set<std::string> oldset(old_names.begin(), old_names.end());
        std::unordered_set<std::string> newset(new_names.begin(), new_names.end());
        std::vector<std::string> fresh;
        for (auto &nm : new_names) {
            if (!oldset.count(nm)) fresh.push_back(nm);
        }
        std::shuffle(fresh.begin(), fresh.end(), RNG);
        std::vector<std::string> kept;
        for (auto &nm : old.bag) {
            if (newset.count(nm)) kept.push_back(nm);
        }
        kept.insert(kept.end(), fresh.begin(), fresh.end());
        neu.bag = kept;
    } else {
        std::string next_name;
        bool have = false;
        if (!old_names.empty() && old.cursor < old_names.size()) {
            next_name = old_names[old.cursor];
            have = true;
        }
        neu.cursor = anchor_index(next_name, have, neu.entries);
    }
}

// ---- the scanner --------------------------------------------------------

using Registry = std::unordered_map<std::string, std::shared_ptr<Directory>>;

inline std::shared_ptr<Directory> scan(const fs::path &path, const std::string &name,
                                       Registry &registry, Warnings &warnings,
                                       const Registry *old_registry = nullptr) {
    std::error_code ec;
    fs::path canon = fs::canonical(path, ec);
    std::string real = ec ? path.string() : canon.string();
    bool is_link = fs::is_symlink(fs::symlink_status(path, ec));

    auto mismatch_warn = [&](const Directory &node) {
        if (is_link && mode_of(name) != node.mode) {
            warnings.push_back("symlink '" + name + "' ignores its suffix; shares target '" +
                               node.name + "' (same cursor)");
        }
    };

    auto found = registry.find(real);
    if (found != registry.end()) {
        mismatch_warn(*found->second);
        return found->second;
    }

    std::string real_name = fs::path(real).filename().string();
    if (real_name.empty()) real_name = name;

    auto node = std::make_shared<Directory>();
    node->path = real;
    node->name = real_name;
    node->mode = mode_of(real_name);
    registry[real] = node;
    mismatch_warn(*node);

    std::vector<fs::directory_entry> raw;
    for (auto &de : fs::directory_iterator(real, fs::directory_options::skip_permission_denied, ec)) {
        raw.push_back(de);
    }

    std::vector<std::shared_ptr<Entry>> entries;
    for (auto &de : raw) {
        std::string child = de.path().filename().string();
        if (is_junk(child)) continue;
        fs::path full = fs::path(real) / child;
        if (fs::is_directory(de.status())) {
            if (is_archive(child)) continue;
            auto child_node = scan(full, child, registry, warnings, old_registry);
            if (fs::is_symlink(de.symlink_status())) {
                entries.push_back(std::make_shared<LinkRef>(child, child_node.get()));
            } else {
                entries.push_back(child_node);
            }
        } else if (fs::is_regular_file(de.status())) {
            if (is_image(child)) {
                entries.push_back(std::make_shared<Leaf>(full.string(), child));
            } else if (looks_like_alias(full.string())) {
                // a macOS Finder alias: resolve it and treat like a symlink
                std::string target = resolve_alias(full.string());
                if (!target.empty() && fs::is_directory(target, ec)) {
                    auto child_node = scan(target, child, registry, warnings, old_registry);
                    entries.push_back(std::make_shared<LinkRef>(child, child_node.get()));
                } else if (!target.empty() && fs::is_regular_file(target, ec) &&
                           is_image(fs::path(target).filename().string())) {
                    entries.push_back(std::make_shared<Leaf>(target, child));
                }
                // unresolvable / points at nothing usable -> skip silently
            }
            // any other non-image file is skipped silently
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const std::shared_ptr<Entry> &a, const std::shared_ptr<Entry> &b) {
                  return natcmp(a->name, b->name) < 0;
              });
    node->entries = std::move(entries);

    if (old_registry) {
        auto oit = old_registry->find(real);
        if (oit != old_registry->end()) transfer_state(*oit->second, *node, warnings);
    }
    return node;
}

inline std::shared_ptr<Directory> build(const fs::path &root_path, Registry &registry, Warnings &w) {
    std::error_code ec;
    fs::path canon = fs::canonical(root_path, ec);
    std::string base = fs::path(ec ? root_path : canon).filename().string();
    return scan(root_path, base, registry, w, nullptr);
}

inline std::shared_ptr<Directory> rescan(const fs::path &root_path, const Registry &old_registry,
                                         Registry &registry, Warnings &w) {
    std::error_code ec;
    fs::path canon = fs::canonical(root_path, ec);
    std::string base = fs::path(ec ? root_path : canon).filename().string();
    return scan(root_path, base, registry, w, &old_registry);
}

}  // namespace mega
