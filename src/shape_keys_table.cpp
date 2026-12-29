#include "shape_keys.h"

#include <cstdlib>
#include <vector>

namespace ShapeKeys {
namespace {

std::string Lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c == '/') c = '\\';
    }
    return s;
}

}  // namespace

std::string DiffusePart(const std::string& path) {
    std::string p = Lower(path);
    const size_t at = p.rfind("textures\\");
    if (at != std::string::npos) p.erase(0, at + 9);
    while (!p.empty() && p[0] == '\\') p.erase(0, 1);
    return p;
}

namespace {

std::string RowKey(uint64_t fingerprint, const std::string& diffuse) {
    return std::to_string(fingerprint) + "|" + diffuse;
}

}  // namespace

size_t Table::Read(std::istream& in, size_t& rejected) {
    size_t rows = 0;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> f;
        for (size_t a = 0;;) {
            const size_t b = line.find('|', a);
            f.push_back(line.substr(a, b == std::string::npos ? std::string::npos : b - a));
            if (b == std::string::npos) break;
            a = b + 1;
        }
        char* end = nullptr;
        const uint64_t fingerprint = f[0].size() == 16 ? strtoull(f[0].c_str(), &end, 16) : 0;
        const std::string model = f.size() == 6 ? Lower(f[2]) : std::string();
        const bool band = f.size() == 6 && f[5].size() == 1 && f[5][0] >= '0' && f[5][0] <= '2';
        const bool index = f.size() == 6 && !f[4].empty() && f[4].find_first_not_of("0123456789") == std::string::npos;
        if (fingerprint == 0 || *end != 0 || !band || !index ||
            model.size() < 5 || model.compare(model.size() - 4, 4, ".nif") != 0) {
            ++rejected;
            continue;
        }
        std::string name = f[2] + "|" + f[3] + "|" + f[4];
        if (f[5] != "0") name += "|band" + f[5];
        const std::string picture = DiffusePart(f[1]);
        m_names.emplace(RowKey(fingerprint, picture), std::move(name));
        m_pictures.insert(picture);
        ++rows;
    }
    return rows;
}

const std::string* Table::Find(uint64_t fingerprint, const char* diffuse) const {
    if (m_names.empty() || diffuse == nullptr) return nullptr;
    const auto it = m_names.find(RowKey(fingerprint, DiffusePart(diffuse)));
    return it == m_names.end() ? nullptr : &it->second;
}

bool Table::Lists(const char* diffuse) const {
    return diffuse != nullptr && !m_pictures.empty() && m_pictures.count(DiffusePart(diffuse)) != 0;
}

}  // namespace ShapeKeys
