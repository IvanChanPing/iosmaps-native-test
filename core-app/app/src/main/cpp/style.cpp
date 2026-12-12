// style.cpp — see style.hpp. Bit layout and field order: JOURNAL.md "SLICE 2 FACTS" (VectorKit 24B156 decodeStyl).
#include "style.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <zlib.h>

namespace iosmaps::core::style {
namespace {
// Purpose: bound untrusted sheet allocation and repeated DAG expansion, independently of recursion depth.
// Invocation: parse counts/chapters and each public match/resolve call. Contract: OUR safety limits, not Apple style
// tunables; 64 MiB total inflated bytes, 2^20 entries per chapter and 2^20 work units per evaluation. Exhaustion throws
// StyleError through core's existing diagnostic path. Verification: CI parses the real sheet and runs host style checks.
constexpr std::size_t kMaxSheetBytes = 64u * 1024u * 1024u, kMaxWork = 1u << 20;
void spend(std::size_t& left, std::size_t amount = 1) {
    if (amount > left) throw StyleError("stylesheet: work budget exceeded");
    left -= amount;
}
// Chapter-1 property index -> PropertyID (VectorKit table 0x1b773b2a0, 497 entries; 516 = not a known property).
constexpr std::uint16_t kPropertyIds[] = {
    91, 92, 93, 94, 95, 96, 97, 98, 99, 100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114,
    115, 116, 516, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 516, 129, 130, 131, 132, 133, 134, 135, 516,
    136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150, 151, 516, 516, 516, 516, 516, 516, 152, 153,
    154, 155, 156, 157, 158, 159, 516, 516, 160, 161, 516, 516, 516, 162, 163, 164, 516, 165, 516, 516, 516, 516, 516, 516,
    516, 516, 166, 516, 167, 168, 169, 170, 171, 516, 172, 173, 174, 175, 176, 177, 178, 516, 516, 179, 180, 181, 182, 183,
    184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194, 516, 195, 516, 516, 516, 516, 516, 516, 516, 516, 516, 516, 516,
    516, 516, 516, 516, 516, 196, 197, 198, 199, 200, 201, 202, 203, 204, 205, 206, 516, 516, 516, 516, 207, 208, 209, 210,
    211, 212, 213, 516, 516, 516, 516, 516, 214, 215, 216, 217, 218, 219, 220, 221, 516, 222, 223, 224, 225, 226, 227, 516,
    228, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 239, 516, 516, 240, 516, 241, 242, 243, 244, 245, 516, 246, 247,
    248, 249, 250, 251, 252, 253, 254, 255, 256, 257, 258, 259, 260, 261, 262, 263, 264, 516, 516, 516, 516, 516, 265, 266,
    267, 516, 516, 268, 269, 516, 270, 271, 272, 516, 516, 516, 273, 274, 275, 276, 277, 278, 279, 280, 281, 282, 283, 284,
    285, 286, 287, 288, 289, 290, 291, 292, 293, 294, 295, 296, 297, 298, 299, 300, 301, 302, 303, 304, 305, 306, 307, 308,
    309, 310, 311, 312, 313, 314, 315, 316, 317, 318, 319, 320, 321, 322, 323, 324, 325, 326, 327, 328, 329, 330, 331, 332,
    333, 334, 335, 336, 337, 338, 339, 340, 516, 341, 342, 343, 344, 345, 346, 347, 348, 349, 350, 351, 352, 353, 354, 355,
    356, 357, 358, 359, 360, 361, 362, 363, 364, 365, 366, 367, 368, 369, 370, 371, 372, 373, 374, 375, 376, 377, 378, 379,
    380, 381, 382, 383, 384, 385, 386, 387, 388, 389, 390, 391, 392, 393, 394, 395, 396, 397, 398, 399, 400, 401, 402, 403,
    404, 405, 406, 407, 408, 516, 409, 410, 411, 412, 413, 414, 415, 416, 417, 418, 419, 420, 421, 422, 423, 424, 425, 426,
    427, 428, 429, 430, 431, 432, 433, 434, 435, 436, 437, 438, 439, 440, 441, 442, 443, 444, 445, 446, 447, 448, 449, 450,
    451, 452, 453, 454, 455, 456, 457, 458, 459, 460, 461, 462, 463, 464, 465, 466, 467, 468, 469, 470, 471, 472, 473, 474,
    475, 476, 477, 478, 479, 480, 481, 482, 483, 484, 485, 486, 487, 488, 489, 490, 491, 492, 493, 494, 495, 496, 497, 498,
    499, 500, 501, 502, 503, 504, 505, 506, 507, 508, 509, 510, 511, 512, 513, 514, 515,
};

// geo::ibitstream as the stylesheet uses it: uint(n) = ceil(n/8) 8-bit chunks taken MSB-first from the bit stream and
// assembled LITTLE-endian (the last chunk holds n%8 bits); bitsMsb(n) = plain MSB-first; varint = LEB128 over 8-bit chunks.
class Bits {
public:
    Bits(const std::vector<std::uint8_t>& data) : d_(data.data()), n_(data.size()) {}
    std::size_t pos() const { return pos_; }
    std::size_t total() const { return n_ * 8; }
    void seek(std::size_t bit) {
        if (bit > total()) throw StyleError("stylesheet: seek past chapter end");
        pos_ = bit;
    }
    void align() { if (pos_ & 7) seek((pos_ | 7) + 1); }
    // Validate collection counts BEFORE resize/iteration; every encoded entry needs at least minBits bits.
    std::uint32_t count(unsigned width, unsigned minBits = 1) {
        const auto n = uint(width);
        if (n > (total() - pos_) / minBits) throw StyleError("stylesheet: count exceeds chapter");
        spend(entriesLeft_, n);
        return n;
    }
    std::uint32_t bitsMsb(unsigned count) {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < count; ++i, ++pos_) {
            if ((pos_ >> 3) >= n_) throw StyleError("stylesheet: read past chapter end");
            v = (v << 1) | ((d_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u);
        }
        return v;
    }
    std::uint32_t byte() {
        const std::size_t i = pos_ >> 3, o = pos_ & 7;
        if (i >= n_ || (o && i + 1 >= n_)) throw StyleError("stylesheet: read past chapter end");
        std::uint32_t b = d_[i];
        if (o) b = ((b << o) & 0xFFu) | ((i + 1 < n_ ? d_[i + 1] : 0u) >> (8 - o));
        pos_ += 8;
        return b;
    }
    std::uint32_t uint(unsigned count) {
        if (count > 32) throw StyleError("stylesheet: field wider than 32 bits");
        std::uint64_t v = 0;
        const unsigned full = count / 8, rem = count % 8;
        for (unsigned k = 0; k < full; ++k) v |= std::uint64_t{byte()} << (8 * k);
        if (rem) v |= std::uint64_t{bitsMsb(rem)} << (8 * full);
        return static_cast<std::uint32_t>(v);
    }
    std::uint64_t varint() {
        std::uint64_t v = 0;
        for (unsigned i = 0, shift = 0; i < 10; ++i, shift += 7) {
            const std::uint32_t b = byte();
            if (shift == 63 && b > 1) throw StyleError("stylesheet: varint overflow");
            if (shift < 64) v |= std::uint64_t{b & 0x7Fu} << shift;
            if (b < 0x80) return v;
        }
        throw StyleError("stylesheet: varint longer than 10 bytes");
    }
    void skipString() { while (byte() != 0) {} }

private:
    const std::uint8_t* d_;
    std::size_t n_;
    std::size_t pos_ = 0;
    std::size_t entriesLeft_ = kMaxWork;
};

std::uint32_t le32(const std::uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (std::uint32_t{p[3]} << 24); }

// Container: "STYL", u16 chapter count, 14-byte entries (u16 id, u32 start, u32 end, u32 uncompressed size); zlib chapters.
std::map<std::uint32_t, std::vector<std::uint8_t>> chapters(const std::uint8_t* d, std::size_t size) {
    if (size < 6 || size > kMaxSheetBytes || std::memcmp(d, "STYL", 4) != 0) throw StyleError("stylesheet: not STYL or too large");
    const std::uint32_t count = d[4] | (d[5] << 8);
    if (6 + std::size_t{count} * 14 > size) throw StyleError("stylesheet: chapter table truncated");
    std::map<std::uint32_t, std::vector<std::uint8_t>> out;
    std::size_t remaining = kMaxSheetBytes;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = d + 6 + 14 * std::size_t{i};
        const std::uint32_t id = e[0] | (e[1] << 8), start = le32(e + 2), end = le32(e + 6), length = le32(e + 10);
        if (start < 6 + std::size_t{count} * 14 || start > end || end > size || length > remaining || out.count(id))
            throw StyleError("stylesheet: bad or duplicate chapter extent");
        remaining -= length;
        std::vector<std::uint8_t> body(length);
        uLongf produced = length;
        if (uncompress(body.data(), &produced, d + start, end - start) != Z_OK || produced != length)
            throw StyleError("stylesheet: chapter does not inflate to its stated size");
        out[id] = std::move(body);
    }
    return out;
}

using RawMap = std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>>;
void put(RawMap& map, std::uint32_t pid, std::vector<std::uint8_t> value) {
    for (auto& kv : map) if (kv.first == pid) { kv.second = std::move(value); return; }
    map.emplace_back(pid, std::move(value));
}
const std::vector<std::uint8_t>* find(const RawMap& map, std::uint32_t pid) {
    for (const auto& kv : map) if (kv.first == pid) return &kv.second;
    return nullptr;
}
const std::uint32_t* attrValue(const Attrs& attrs, std::uint32_t key) {
    const auto it = std::lower_bound(attrs.begin(), attrs.end(), key, [](const auto& kv, std::uint32_t k) { return kv.first < k; });
    return it != attrs.end() && it->first == key ? &it->second : nullptr;
}
bool conditionHolds(const std::vector<Sheet::Condition>& conditions, const Attrs& attrs, std::size_t& work) {
    for (const auto& c : conditions) {
        spend(work, 1 + c.values.size());
        const auto* v = attrValue(attrs, c.attr);
        if (!v || std::find(c.values.begin(), c.values.end(), *v) == c.values.end()) return false;
    }
    return true;
}
bool inZoom(const Sheet::ZoomEntry& z, int zoom) {
    return static_cast<double>(z.minZoom8) / 8.0 - 0.001 <= zoom && zoom < static_cast<double>(z.maxZoom8) / 8.0;
}
}  // namespace

std::unique_ptr<Sheet> Sheet::parse(const std::uint8_t* data, std::size_t size) {
    if (!data && size) throw StyleError("stylesheet: no data");
    auto ch = chapters(data, size);
    for (std::uint32_t id : {1u, 20u, 21u, 30u})
        if (!ch.count(id)) throw StyleError("stylesheet: chapter " + std::to_string(id) + " missing");
    std::unique_ptr<Sheet> sheet(new Sheet());
    std::string summary;
    auto consumed = [&](const char* name, const Bits& b) {
        if (b.pos() > b.total() || b.total() - b.pos() >= 8) throw StyleError(std::string("stylesheet: ") + name + " not fully consumed");
        summary += std::string(name) + " " + std::to_string(b.pos()) + "/" + std::to_string(b.total()) + " ";
    };

    // Chapter 1: header.
    Bits h(ch[1]);
    h.varint();                                   // version
    const bool debug = h.bitsMsb(1) != 0;
    for (std::uint32_t i = 0, n = h.count(8); i < n; ++i) h.bitsMsb(1);   // modes
    const std::uint32_t attrCount = h.uint(16);
    const unsigned featureBits = h.bitsMsb(5) + 1, clientBits = h.uint(5) + 1;
    std::map<std::uint32_t, unsigned> valueBits;
    auto readAttr = [&](Bits& b) {
        if (b.bitsMsb(1)) return b.uint(featureBits);
        const auto value = b.uint(clientBits);
        if (value > UINT32_MAX - 0x10000u) throw StyleError("stylesheet: client attribute overflow");
        return value + 0x10000u;
    };
    for (std::uint32_t i = 0; i < attrCount; ++i) {
        const std::uint32_t a = readAttr(h);
        valueBits[a] = h.bitsMsb(5) + 1;
    }
    const unsigned propBits = h.uint(5) + 1;
    struct Prop { std::uint32_t kind; std::uint64_t size; };
    std::map<std::uint32_t, Prop> props;
    for (std::uint32_t i = 0, n = h.count(propBits, propBits + 2); i < n; ++i) {
        const std::uint32_t index = h.uint(propBits), kind = h.uint(2);
        props[index] = {kind, kind < 2 ? h.varint() : 0};
    }
    consumed("ch1", h);
    auto bitsOf = [&](std::uint32_t attr) {
        const auto it = valueBits.find(attr);
        if (it == valueBits.end()) throw StyleError("stylesheet: attribute without value width");
        return it->second;
    };

    // Chapter 20: property sets (values stay in the chapter; entries point at them).
    sheet->sets20_ = std::move(ch[20]);
    Bits s(sheet->sets20_);
    const unsigned setBits = s.bitsMsb(5) + 1;
    sheet->sets_.resize(s.count(setBits, propBits));
    for (auto& set : sheet->sets_) {
        for (std::uint32_t i = 0, n = s.count(propBits, propBits); i < n; ++i) {
            const std::uint32_t index = s.uint(propBits);
            const auto p = props.find(index);
            if (p == props.end()) throw StyleError("stylesheet: property set names an unknown property");
            if (index >= sizeof kPropertyIds / sizeof kPropertyIds[0]) throw StyleError("stylesheet: property index outside table");
            const auto kind = p->second.kind;
            const std::uint64_t units = kind < 2 ? p->second.size : kind == 2 ? 1 : s.varint();
            const unsigned unitBits = kind == 1 || kind == 3 ? 8 : 1;
            if (units > (1u << 24) / unitBits) throw StyleError("stylesheet: property value too large");
            const std::uint64_t bits = units * unitBits;
            set.push_back({kPropertyIds[index], s.pos(), static_cast<std::uint32_t>(bits), static_cast<std::uint8_t>(p->second.kind)});
            s.seek(s.pos() + bits);
            if (s.pos() > s.total()) throw StyleError("stylesheet: property value past chapter end");
        }
    }
    consumed("ch20", s);

    // Chapter 21: styles.
    Bits t(ch[21]);
    const unsigned inhBits = t.bitsMsb(5) + 1, zoomCountBits = t.bitsMsb(5) + 1, condStyleBits = t.bitsMsb(5) + 1,
                   condBits = t.bitsMsb(5) + 1, condValueBits = t.uint(5) + 1, styleBits = t.uint(5) + 1;
    auto zooms = [&]() {
        std::vector<ZoomEntry> out(t.count(zoomCountBits, 16 + setBits));
        for (auto& z : out) { z.minZoom8 = t.uint(8); z.maxZoom8 = t.uint(8); z.set = t.uint(setBits); }
        return out;
    };
    sheet->styles_.resize(t.count(styleBits, 8 + inhBits + setBits + zoomCountBits + condStyleBits));
    for (auto& st : sheet->styles_) {
        if (debug) t.skipString();
        st.score = t.varint();
        st.inherits.resize(t.count(inhBits, styleBits));
        for (auto& i : st.inherits) i = t.uint(styleBits);
        st.set = t.uint(setBits);
        st.zooms = zooms();
        st.conditionals.resize(t.count(condStyleBits, condBits + setBits + zoomCountBits));
        for (auto& c : st.conditionals) {
            c.conditions.resize(t.count(condBits));
            for (auto& cond : c.conditions) {
                cond.attr = readAttr(t);
                const unsigned vb = bitsOf(cond.attr);
                cond.values.resize(t.count(condValueBits, vb));
                for (auto& v : cond.values) v = t.uint(vb);
            }
            c.set = t.uint(setBits);
            c.zooms = zooms();
        }
    }
    consumed("ch21", t);

    // Chapter 30: matching graph (end chains, then node chunks; byte-aligned between regions and chunks).
    Bits g(ch[30]);
    const unsigned endChainBits = g.bitsMsb(5) + 1, chainLenBits = g.bitsMsb(5) + 1, valCountBits = g.bitsMsb(5) + 1,
                   nodeBits = g.bitsMsb(5) + 1, childBits = g.uint(5) + 1, chunkBits = g.uint(5) + 1;
    g.uint(chunkBits);                            // chain chunk length
    g.align();
    sheet->chains_.resize(g.count(endChainBits, chainLenBits));
    for (auto& chain : sheet->chains_) {
        chain.resize(g.count(chainLenBits));
        for (auto& cond : chain) {
            cond.attr = readAttr(g);
            const unsigned vb = bitsOf(cond.attr);
            cond.values.resize(g.count(valCountBits, vb));
            for (auto& v : cond.values) v = g.uint(vb);
        }
    }
    g.align();
    const std::uint32_t declaredNodes = g.uint(nodeBits), chunkCount = g.count(nodeBits, chunkBits + nodeBits);
    for (std::uint32_t c = 0; c < chunkCount; ++c) {
        g.uint(chunkBits);                        // chunk length
        for (std::uint32_t i = 0, n = g.count(nodeBits); i < n; ++i) {
            Node node;
            if (g.bitsMsb(1)) {
                node.terminal = true;
                node.style = g.uint(styleBits);
                node.endChain = g.uint(endChainBits);
            } else {
                node.attr = readAttr(g);
                if (g.bitsMsb(1)) node.undefinedChild = g.uint(nodeBits);
                const unsigned vb = bitsOf(node.attr);
                node.children.resize(g.count(childBits, vb + nodeBits));
                for (auto& kid : node.children) { kid.first = g.uint(vb); kid.second = g.uint(nodeBits); }
            }
            sheet->nodes_.push_back(std::move(node));
        }
        g.align();
    }
    consumed("ch30", g);

    // Every index must point inside its table before anything walks the graph.
    const auto nodeCount = sheet->nodes_.size(), styleCount = sheet->styles_.size(), setCount = sheet->sets_.size();
    for (const auto& n : sheet->nodes_) {
        if (n.terminal ? (n.style >= styleCount || n.endChain >= sheet->chains_.size())
                       : (n.undefinedChild >= static_cast<std::int64_t>(nodeCount) ||
                          std::any_of(n.children.begin(), n.children.end(), [&](const auto& k) { return k.second >= nodeCount; })))
            throw StyleError("stylesheet: graph index out of range");
    }
    for (const auto& st : sheet->styles_) {
        bool bad = st.set >= setCount || std::any_of(st.inherits.begin(), st.inherits.end(), [&](auto i) { return i >= styleCount; });
        for (const auto& z : st.zooms) bad = bad || z.set >= setCount;
        for (const auto& c : st.conditionals) {
            bad = bad || c.set >= setCount;
            for (const auto& z : c.zooms) bad = bad || z.set >= setCount;
        }
        if (bad) throw StyleError("stylesheet: style index out of range");
    }
    if (nodeCount == 0 || nodeCount != declaredNodes) throw StyleError("stylesheet: matching graph count mismatch");
    summary += "nodes " + std::to_string(nodeCount) + "/" + std::to_string(declaredNodes);
    sheet->summary_ = summary;
    return sheet;
}

std::pair<int, std::uint64_t> Sheet::matchFrom(const Attrs& attrs, std::uint32_t index, int depth, std::size_t& work) const {
    if (depth > 256) throw StyleError("stylesheet: matching graph too deep");
    for (int steps = 0; steps < 1 << 20; ++steps) {
        spend(work);
        const Node& n = nodes_[index];
        if (n.terminal) {
            if (!conditionHolds(chains_[n.endChain], attrs, work)) return {-1, 0};
            return {static_cast<int>(n.style), styles_[n.style].score};
        }
        const auto* v = attrValue(attrs, n.attr);
        if (!v) {
            if (n.undefinedChild < 0) return {-1, 0};
            index = static_cast<std::uint32_t>(n.undefinedChild);
            continue;
        }
        spend(work, n.children.size());
        const auto kid = std::find_if(n.children.begin(), n.children.end(), [&](const auto& k) { return k.first == *v; });
        if (n.undefinedChild < 0) {
            if (kid == n.children.end()) return {-1, 0};
            index = kid->second;
            continue;
        }
        if (kid == n.children.end()) { index = static_cast<std::uint32_t>(n.undefinedChild); continue; }
        const auto a = matchFrom(attrs, kid->second, depth + 1, work);
        const auto b = matchFrom(attrs, static_cast<std::uint32_t>(n.undefinedChild), depth + 1, work);
        return b.second <= a.second ? a : b;   // equal scores: the value branch wins
    }
    throw StyleError("stylesheet: matching graph has a cycle");
}

int Sheet::match(const Attrs& attrs) const { std::size_t work = kMaxWork; return matchFrom(attrs, 0, 0, work).first; }

void Sheet::applySet(std::uint32_t set, RawMap& out, std::size_t& work) const {
    Bits b(sets20_);
    for (const auto& e : sets_[set]) {
        spend(work, 1 + out.size() + (e.bits + 7) / 8);
        b.seek(e.bitStart);
        std::vector<std::uint8_t> value;
        if (e.kind == 2) {
            value.push_back(static_cast<std::uint8_t>(b.bitsMsb(1)));
        } else if (e.bits % 8 == 0) {
            value.resize(e.bits / 8);
            for (auto& byte : value) byte = static_cast<std::uint8_t>(b.uint(8));
        } else {
            const std::uint32_t v = b.uint(e.bits);   // throws above 32 bits
            for (std::uint32_t k = 0; k < (e.bits + 7) / 8; ++k) value.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
        }
        put(out, e.pid, std::move(value));
    }
}

void Sheet::applyStyle(std::uint32_t style, int zoom, RawMap& out, int depth, std::size_t& work) const {
    spend(work);
    if (depth > 64) throw StyleError("stylesheet: inheritance too deep");
    const Style& st = styles_[style];
    for (auto parent : st.inherits) applyStyle(parent, zoom, out, depth + 1, work);
    applySet(st.set, out, work);
    spend(work, st.zooms.size());
    for (const auto& z : st.zooms) if (inZoom(z, zoom)) applySet(z.set, out, work);
}

void Sheet::flatConditionals(std::uint32_t style, std::vector<std::pair<std::uint32_t, std::uint32_t>>& out, int depth,
                             std::size_t& work) const {
    spend(work);
    if (depth > 64) throw StyleError("stylesheet: inheritance too deep");
    std::vector<std::pair<std::uint32_t, std::uint32_t>> inherited;
    for (auto parent : styles_[style].inherits) flatConditionals(parent, inherited, depth + 1, work);
    spend(work, inherited.size() + styles_[style].conditionals.size());
    std::set<std::pair<std::uint32_t, std::uint32_t>> seen;
    const auto start = out.size();
    for (auto i = inherited.rbegin(); i != inherited.rend(); ++i) {   // keep LAST occurrence, without quadratic scanning
        if (seen.insert(*i).second) out.push_back(*i);
    }
    std::reverse(out.begin() + static_cast<std::ptrdiff_t>(start), out.end());
    for (std::uint32_t j = 0; j < styles_[style].conditionals.size(); ++j) out.emplace_back(style, j);
}

Sheet::Values Sheet::resolve(int style, const Attrs& attrs, int zoom) const {
    Values v;
    if (style < 0 || static_cast<std::size_t>(style) >= styles_.size()) return v;
    std::size_t work = kMaxWork;
    applyStyle(static_cast<std::uint32_t>(style), zoom, v.raw, 0, work);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> conditionals;
    flatConditionals(static_cast<std::uint32_t>(style), conditionals, 0, work);
    for (const auto& [owner, index] : conditionals) {
        const Conditional& c = styles_[owner].conditionals[index];
        if (!conditionHolds(c.conditions, attrs, work)) continue;
        applySet(c.set, v.raw, work);
        spend(work, c.zooms.size());
        for (const auto& z : c.zooms) if (inZoom(z, zoom)) applySet(z.set, v.raw, work);
    }
    return v;
}

Attrs Sheet::textAttributes(const Attrs& attrs){
    Attrs line=attrs;
    const auto set=[&](std::uint32_t key,bool onlyAbsent){
        auto i=std::lower_bound(line.begin(),line.end(),key,[](const auto& a,auto b){return a.first<b;});
        if(i==line.end()||i->first!=key)line.insert(i,{key,0});else if(!onlyAbsent)i->second=0;
    };
    set(65612,true);set(65594,false);return line;
}

std::array<float,2> Sheet::labelBounds(int style,const Attrs& attrs) const {
    if(style<0)return {252,252};
    std::uint32_t visible=0,text=0;
    for(int z=0;z<24;++z){const auto v=resolve(style,attrs,z);
        if(!v.has(91)||v.integer(91))visible|=1u<<z;
        if(!v.has(123)||v.integer(123))text|=1u<<z;
    }
    const auto first=[](std::uint32_t mask){for(int z=0;z<24;++z)if(mask&(1u<<z))return float(z);return 252.f;};
    const auto end=[](std::uint32_t mask){if(!mask||(mask&(1u<<23)))return 252.f;for(int z=22;z>=0;--z)if(mask&(1u<<z))return float(z+1);return 252.f;};
    const auto line=textAttributes(attrs);
    const int lineStyle=match(line);float rank=0;
    if(lineStyle>=0)resolve(lineStyle,line,0).number(120,rank);
    if(rank<0||rank>252)throw StyleError("invalid road label rank");
    return {std::max(rank,std::max(first(visible),first(text))),std::min(end(visible),end(text))};
}

bool Sheet::Values::has(std::uint32_t pid) const { return find(raw, pid) != nullptr; }

bool Sheet::Values::colour(std::uint32_t pid, std::uint32_t& argb) const {
    const auto* v = find(raw, pid);
    if (!v || v->size() != 4) return false;
    const auto& b = *v;   // A, B, G, R
    argb = (std::uint32_t{b[0]} << 24) | (std::uint32_t{b[3]} << 16) | (std::uint32_t{b[2]} << 8) | b[1];
    return true;
}

bool Sheet::Values::number(std::uint32_t pid, float& value) const {
    const auto* v = find(raw, pid);
    if (!v || v->size() != 4) return false;
    const std::uint32_t bits = le32(v->data());
    std::memcpy(&value, &bits, sizeof value);
    if (!std::isfinite(value)) throw StyleError("stylesheet: non-finite numeric property");
    return true;
}

std::uint32_t Sheet::Values::integer(std::uint32_t pid) const {
    const auto* v = find(raw, pid);
    if (!v) return 0;
    std::uint32_t out = 0;
    for (std::size_t k = 0; k < v->size() && k < 4; ++k) out |= std::uint32_t{(*v)[k]} << (8 * k);
    return out;
}
}  // namespace iosmaps::core::style
