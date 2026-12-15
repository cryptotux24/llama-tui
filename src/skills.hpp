// Local Claude-compatible skills: <cwd>/.claude/skills/<name>/SKILL.md.
//
// The chat client merges these into the server's skills_list result and
// answers skills_read from them first, falling back to the server when the
// skill is not present locally. "Claude compatible" means: one folder per
// skill under .claude/skills, each with a SKILL.md whose YAML frontmatter
// carries at least "name" and "description".
//
// Header-only, POSIX only (dirent/stat), no external dependencies.
#pragma once

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <string>
#include <vector>

namespace local_skills {

struct Skill {
    std::string dir;          // folder name under .claude/skills
    std::string name;         // frontmatter "name" (falls back to dir)
    std::string description;  // frontmatter "description"
};

inline const char* kSkillsDir = ".claude/skills";

// Read a file fully; empty string when unreadable. Capped so a huge or
// hostile file cannot blow up memory.
inline std::string read_file(const std::string& path,
                             size_t max_bytes = 4u * 1024 * 1024) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return {};
    std::string out;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() < max_bytes) {
        out.append(buf, n);
    }
    fclose(f);
    if (out.size() > max_bytes) out.resize(max_bytes);
    return out;
}

// Value of "key:" inside the YAML frontmatter (the block between the first
// two "---" lines). Simple single-line "key: value" parsing - good enough
// for the name/description fields of a SKILL.md.
inline std::string frontmatter_field(const std::string& md, const std::string& key) {
    size_t i = 0;
    int dashes = 0;
    while (i <= md.size()) {
        size_t e = md.find('\n', i);
        std::string line = md.substr(i, e == std::string::npos
                                           ? std::string::npos : e - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "---") {
            dashes++;
            if (dashes >= 2) break; // frontmatter closed
        } else if (dashes == 1) {
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string k = line.substr(0, colon);
                size_t b = k.find_first_not_of(" \t");
                k = (b == std::string::npos) ? std::string() : k.substr(b);
                if (k == key) {
                    std::string v = line.substr(colon + 1);
                    size_t tb = v.find_first_not_of(" \t");
                    if (tb == std::string::npos) return {};
                    v = v.substr(tb);
                    size_t te = v.find_last_not_of(" \t");
                    v = v.substr(0, te + 1);
                    // strip one layer of matching quotes
                    if (v.size() >= 2 &&
                        ((v.front() == '"' && v.back() == '"') ||
                         (v.front() == '\'' && v.back() == '\''))) {
                        v = v.substr(1, v.size() - 2);
                    }
                    return v;
                }
            }
        }
        if (e == std::string::npos) break;
        i = e + 1;
    }
    return {};
}

// A skill name is a single path component: no separators, no "..", no
// control characters. Keeps a model-supplied name from escaping the
// skills directory.
inline bool valid_name(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    if (s.find('/') != std::string::npos) return false;
    if (s.find('\\') != std::string::npos) return false;
    for (char c : s) {
        if (static_cast<unsigned char>(c) < 0x20 || c == static_cast<char>(0x7F)) {
            return false;
        }
    }
    return true;
}

// All skills in .claude/skills of the current working directory, sorted
// by name. Empty when the directory does not exist or holds no skill.
inline std::vector<Skill> scan() {
    std::vector<Skill> out;
    DIR* d = opendir(kSkillsDir);
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string path = std::string(kSkillsDir) + "/" + e->d_name;
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        std::string md = read_file(path + "/SKILL.md");
        if (md.empty()) continue; // not a skill folder without SKILL.md
        Skill s;
        s.dir = e->d_name;
        s.name = frontmatter_field(md, "name");
        if (s.name.empty()) s.name = s.dir;
        s.description = frontmatter_field(md, "description");
        out.push_back(std::move(s));
    }
    closedir(d);
    std::sort(out.begin(), out.end(),
              [](const Skill& a, const Skill& b) { return a.name < b.name; });
    return out;
}

// Content of .claude/skills/<name>/SKILL.md; empty when the name is
// invalid or the skill does not exist locally.
inline std::string read_skill(const std::string& name) {
    if (!valid_name(name)) return {};
    return read_file(std::string(kSkillsDir) + "/" + name + "/SKILL.md");
}

// Markdown section listing the local skills, appended to a skills_list
// result. Empty when there are no local skills.
inline std::string list_section() {
    std::vector<Skill> skills = scan();
    if (skills.empty()) return {};
    std::string out = "Local skills (" + std::string(kSkillsDir) + "):";
    for (const Skill& s : skills) {
        out += "\n- " + s.name;
        if (!s.description.empty()) out += ": " + s.description;
    }
    return out;
}

} // namespace local_skills