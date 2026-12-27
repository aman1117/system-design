#pragma once
/// @file
/// A logging platform in miniature: what the agent does to a line before it leaves the host
/// (PII scrubbing), and the two ways a backend makes logs searchable.
///
///   make_logs(n, seed)       synthetic service logs (logfmt) with planted PII: emails, card
///                            numbers in three formats, bearer tokens, client IPs; and look-alikes
///                            that are NOT PII: 16-digit order ids that fail the Luhn check
///   scrub(line)              the agent-side redactor: patterns + Luhn validation + IP truncation
///   naive_scrub(line)        the version everyone writes first (the negative control)
///   FullTextIndex            Lucene/Elasticsearch-style inverted index: token -> postings list
///                            (delta + varint encoded). A needle query reads one postings list.
///   LabelIndex               Loki-style: index only the stream labels (service, level); lines go
///                            to compressed chunks (compress.hpp). A query picks streams by label,
///                            then decompresses and greps every chunk of those streams.
///   grep(lines, needle)      the brute-force reference both must match
///   monthly_storage_cost()   the bill for each design, from the measured size ratios
///
///     ./run observability/logs

#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/dict.hpp"
#include "common/fmt.hpp"
#include "common/random.hpp"
#include "common/text.hpp"
#include "observability/compress.hpp"

namespace observability {

using namespace lab;

using Strings = std::vector<std::string>;
using Labels = std::map<std::string, std::string>;

// ---------------------------------------------------------------- data

/// The checksum of card numbers: from the right, double every second digit (minus 9 if that gives more
/// than 9) and add everything; the total must end in 0. One random number in ten passes.
inline bool luhn_ok(std::string_view digits) {
    int total = 0;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        const int d = digits[digits.size() - 1 - i] - '0';
        total += i % 2 == 0 ? d : d > 4 ? 2 * d - 9 : 2 * d;
    }
    return total % 10 == 0;
}
/// The last digit that makes the number pass.
inline char luhn_digit(const std::string& body) {
    char d = '0';
    while (!luhn_ok(body + d)) ++d;
    return d;
}
inline std::string random_text(Random& rng, std::string_view alphabet, int length) {
    std::string s;
    for (int i = 0; i < length; ++i) s += rng.choice(alphabet);
    return s;
}
/// A valid card number written in one of three ways: 16 digits, or groups of 4 with spaces or dashes.
inline std::string random_card(Random& rng) {
    const std::string body = "4" + random_text(rng, "0123456789", 14), digits = body + luhn_digit(body);
    const i64 style = rng.randrange(3);
    if (style == 0) return digits;
    return join({digits.substr(0, 4), digits.substr(4, 4), digits.substr(8, 4), digits.substr(12)},
                style == 1 ? " " : "-");
}
/// 16 digits that fail the check: any last digit but the valid one.
inline std::string random_order_id(Random& rng) {
    const std::string body = random_text(rng, "0123456789", 15);
    return body + std::to_string((luhn_digit(body) - '0' + 1 + rng.randrange(9)) % 10);
}

struct Record {
    Labels labels;  ///< svc and level
    std::string line;
};
struct Logs {
    std::vector<Record> records;
    std::vector<Strings> pii;     ///< pii[i]: the sensitive strings planted in line i
    std::vector<Strings> decoys;  ///< decoys[i]: the look-alikes that must survive scrubbing
    Strings lines() const {
        Strings out;
        for (const Record& r : records) out.push_back(r.line);
        return out;
    }
};

inline Logs make_logs(int n = 50'000, i64 seed = 0) {
    const Strings services = {"checkout", "cart", "search", "auth", "payments", "catalog"};
    const Strings routes = {"/api/v1/cart", "/api/v1/search", "/api/v1/login", "/api/v1/pay", "/api/v1/items"};
    const Strings names = {"alice", "bob", "carol", "dave", "erin", "frank", "grace", "heidi", "ivan", "judy"};
    Strings levels(17, "info");
    levels.insert(levels.end(), {"warn", "warn", "error"});
    const std::vector<int> statuses = {200, 200, 200, 201, 404};
    const std::string letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

    Random rng(seed);
    Logs out;
    for (int i = 0; i < n; ++i) {
        // One draw per statement: the order of the draws decides the data.
        const std::string svc = rng.choice(services), level = rng.choice(levels);
        const int status = level == "error" ? 500 : rng.choice(statuses);
        const u64 request = rng.getrandbits(64);
        std::string email = rng.choice(names) + ".";
        email += std::to_string(rng.randrange(10'000)) + "@example.com";
        std::string ip = "203.0." + std::to_string(rng.randrange(256)) + ".";
        ip += std::to_string(rng.randrange(1, 255));
        const i64 pod = rng.randrange(8);
        const std::string route = rng.choice(routes);
        const auto ms = static_cast<i64>(rng.expovariate(1.0 / 40));

        std::string line =
            f("ts=2024-05-01T{:02d}:{:02d}:{:02d}.{}00Z", i / 36000 % 24, i / 600 % 60, i / 10 % 60, i % 10);
        line += f(" level={} svc={} pod={}-{} route={} status={} dur_ms={}", level, svc, svc, pod, route, status, ms);
        line += f(" req={:016x} user={} client_ip={}", request, email, ip);
        Strings secrets = {email, ip}, looks;
        if (svc == "payments" && rng.random() < 0.5) {
            secrets.push_back(random_card(rng));
            line += " card=\"" + secrets.back() + "\"";
        }
        if (rng.random() < 0.3) {
            looks.push_back(random_order_id(rng));
            line += " order=" + looks.back();
        }
        if (svc == "auth" && rng.random() < 0.3) {
            secrets.push_back("eyJ" + random_text(rng, letters, 40));
            line += " authorization=\"Bearer " + secrets.back() + "\"";
        }
        line += status == 500 ? " msg=\"upstream timeout\"" : " msg=\"request served\"";
        out.records.push_back({{{"svc", svc}, {"level", level}}, line});
        out.pii.push_back(secrets);
        out.decoys.push_back(looks);
    }
    return out;
}

// ---------------------------------------------------------------- scrubbing

inline bool is_digit(char c) { return '0' <= c && c <= '9'; }
inline bool is_letter(char c) { return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z'); }
inline bool is_word(char c) { return is_digit(c) || is_letter(c) || c == '_'; }
/// The end of the run of characters from position i that are letters, digits or one of `more`.
inline std::size_t end_of_run(std::string_view s, std::size_t i, std::string_view more) {
    while (i < s.size() && (is_digit(s[i]) || is_letter(s[i]) || contains(more, s.substr(i, 1)))) ++i;
    return i;
}
inline std::size_t end_of_digits(std::string_view s, std::size_t i) {
    while (i < s.size() && is_digit(s[i])) ++i;
    return i;
}
inline bool word_starts(std::string_view s, std::size_t i) { return i == 0 || !is_word(s[i - 1]); }

// Each pattern below looks at position i of the text and returns how many characters it matches
// there (0: no match). The regular expression it implements stands above it.

/// [A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}
inline std::size_t email_at(std::string_view s, std::size_t i) {
    const std::size_t at = end_of_run(s, i, "._%+-");
    if (at == i || at == s.size() || s[at] != '@') return 0;
    // The host name ends at the last dot that is followed by two letters or more.
    for (std::size_t dot = end_of_run(s, at + 1, ".-"); --dot > at + 1;) {
        if (s[dot] != '.') continue;
        std::size_t end = dot + 1;
        while (end < s.size() && is_letter(s[end])) ++end;
        if (end - dot > 2) return end - i;
    }
    return 0;
}
/// \bbearer\s+[A-Za-z0-9._~+/-]+=*           (in any mix of upper and lower case)
inline std::size_t bearer_at(std::string_view s, std::size_t i) {
    if ((s[i] != 'b' && s[i] != 'B') || !word_starts(s, i) || lower(s.substr(i, 6)) != "bearer") return 0;
    std::size_t token = i + 6;
    while (token < s.size() && (s[token] == ' ' || s[token] == '\t')) ++token;
    std::size_t end = end_of_run(s, token, "._~+/-");
    if (token == i + 6 || end == token) return 0;
    while (end < s.size() && s[end] == '=') ++end;
    return end - i;
}
/// (?<!\d)(?:\d[ -]?){12,18}\d(?!\d)         13 to 19 digits, with at most one space or dash between two
inline std::size_t card_at(std::string_view s, std::size_t i) {
    if (i > 0 && is_digit(s[i - 1])) return 0;
    std::size_t end = i, best = i;
    for (int digits = 1; digits <= 19 && end < s.size() && is_digit(s[end]); ++digits) {
        ++end;
        if (end < s.size() && is_digit(s[end])) continue;
        if (digits >= 13) best = end;  // a number may only end where no digit follows
        if (end < s.size() && (s[end] == ' ' || s[end] == '-')) ++end;
    }
    return best - i;
}
/// \b\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}\b
inline std::size_t ipv4_at(std::string_view s, std::size_t i) {
    if (!word_starts(s, i)) return 0;
    std::size_t end = i;
    for (int part = 0; part < 4; ++part) {
        if (part > 0 && (end == s.size() || s[end++] != '.')) return 0;
        const std::size_t begin = end;
        end = end_of_digits(s, begin);
        if (end == begin || end - begin > 3) return 0;
    }
    return end < s.size() && is_word(s[end]) ? 0 : end - i;
}
/// \b\d{16}\b
inline std::size_t sixteen_digits_at(std::string_view s, std::size_t i) {
    const std::size_t end = end_of_digits(s, i);
    return word_starts(s, i) && end - i == 16 && (end == s.size() || !is_word(s[end])) ? 16 : 0;
}

/// Go through the text from left to right and put replacement(match) in the place of every match.
template <class Pattern, class Replacement>
std::string replace_matches(std::string_view s, Pattern length_at, Replacement replacement) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t n = length_at(s, i);
        if (n == 0) {
            out += s[i++];
            continue;
        }
        out += replacement(std::string(s.substr(i, n)));
        i += n;
    }
    return out;
}

inline std::string card_or_keep(const std::string& match) {
    std::string digits;
    for (const char c : match)
        if (is_digit(c)) digits += c;
    return luhn_ok(digits) ? "<card>" : match;
}
/// Order matters: tokens first (they can contain anything), then emails, cards (only if the Luhn
/// checksum holds, so order ids survive), then IPs truncated to their /24.
inline std::string scrub(const std::string& line) {
    std::string s = replace_matches(line, bearer_at, [](const std::string& m) { return m.substr(0, 6) + " <token>"; });
    s = replace_matches(s, email_at, [](const std::string&) { return "<email>"; });
    s = replace_matches(s, card_at, card_or_keep);
    return replace_matches(s, ipv4_at, [](const std::string& m) { return m.substr(0, m.rfind('.')) + ".0"; });
}
inline std::string naive_scrub(const std::string& line) {
    const std::string s = replace_matches(line, email_at, [](const std::string&) { return "<email>"; });
    return replace_matches(s, sixteen_digits_at, [](const std::string&) { return "<card>"; });
}

struct ScrubQuality {
    i64 planted = 0, leaked = 0, decoys = 0, decoys_kept = 0;
};
inline ScrubQuality scrub_quality(const Logs& logs, std::string (*scrubber)(const std::string&)) {
    ScrubQuality q;
    const auto found = [](const Strings& parts, const std::string& text) {
        return std::count_if(parts.begin(), parts.end(), [&](const std::string& p) { return contains(text, p); });
    };
    for (std::size_t i = 0; i < logs.records.size(); ++i) {
        const std::string clean = scrubber(logs.records[i].line);
        q.planted += static_cast<i64>(logs.pii[i].size());
        q.leaked += found(logs.pii[i], clean);
        q.decoys += static_cast<i64>(logs.decoys[i].size());
        q.decoys_kept += found(logs.decoys[i], clean);
    }
    return q;
}

// ---------------------------------------------------------------- indexing

/// Lower-case runs of letters, digits and underscores: "status=500" gives {"status", "500"}.
inline Strings tokens_of(std::string_view line) {
    Strings out;
    std::string word;
    for (const char c : lower(line)) {
        if (is_word(c)) {
            word += c;
        } else if (!word.empty()) {
            out.push_back(word);
            word.clear();
        }
    }
    if (!word.empty()) out.push_back(word);
    return out;
}
/// Bytes of a number written 7 bits at a time.
inline int varint_length(int x) {
    int n = 1;
    while (x >= 128) x >>= 7, ++n;
    return n;
}
/// Total size of the lines in a file, one newline each.
inline i64 raw_bytes(const Strings& lines) {
    i64 n = 0;
    for (const std::string& s : lines) n += static_cast<i64>(s.size()) + 1;
    return n;
}
using LineIds = std::vector<int>;  // increasing line numbers

inline LineIds grep(const Strings& lines, const std::string& needle) {
    LineIds out;
    for (std::size_t i = 0; i < lines.size(); ++i)
        if (contains(lines[i], needle)) out.push_back(static_cast<int>(i));
    return out;
}

/// token -> sorted line ids. Size = term dictionary (term bytes + an assumed 8 bytes of per-term
/// overhead) + postings stored as varint deltas. The lines themselves are stored too (compressed),
/// so the index is paid ON TOP of the data. Keeps a reference to `lines`.
class FullTextIndex {
  public:
    explicit FullTextIndex(const Strings& lines) : lines_(lines) {
        for (std::size_t i = 0; i < lines.size(); ++i)
            for (const std::string& t : tokens_of(lines[i])) {
                LineIds& ids = postings_[t];
                if (ids.empty() || ids.back() != static_cast<int>(i))
                    ids.push_back(static_cast<int>(i));  // once per line
            }
    }
    std::size_t terms() const { return postings_.size(); }
    /// The ids are increasing, so store the gaps: small numbers, one byte each when below 128.
    i64 postings_bytes(const std::string& term) const {
        i64 size = 0;
        int previous = 0;
        for (const int id : postings_.get(term)) {
            size += varint_length(id - previous);
            previous = id;
        }
        return size;
    }
    i64 index_bytes() const {
        i64 size = 0;
        for (const auto& [term, ids] : postings_) size += static_cast<i64>(term.size()) + 8 + postings_bytes(term);
        return size;
    }
    struct Result {
        LineIds ids;
        i64 bytes_read = 0;  ///< of postings
    };
    /// Lines containing `needle` (a string made of whole tokens): intersect the postings of its
    /// tokens, then confirm on the candidate lines.
    Result search(const std::string& needle) const {
        Result out;
        std::vector<LineIds> lists;
        for (const std::string& t : tokens_of(needle)) {
            lists.push_back(postings_.get(t));
            out.bytes_read += postings_bytes(t);
        }
        std::stable_sort(lists.begin(), lists.end(),
                         [](const LineIds& a, const LineIds& b) { return a.size() < b.size(); });
        LineIds candidates = lists.empty() ? LineIds{} : lists[0];
        for (std::size_t k = 1; k < lists.size(); ++k) {
            LineIds both;
            std::set_intersection(candidates.begin(), candidates.end(), lists[k].begin(), lists[k].end(),
                                  std::back_inserter(both));
            candidates = both;
        }
        for (const int id : candidates)
            if (contains(lines_[static_cast<std::size_t>(id)], needle)) out.ids.push_back(id);
        return out;
    }

  private:
    const Strings& lines_;
    Dict<std::string, LineIds> postings_;
};

/// Streams keyed by their label set; each stream's lines are cut into ~`chunk_bytes` chunks and
/// compressed. The index maps labels -> chunk references only.
class LabelIndex {
  public:
    explicit LabelIndex(const std::vector<Record>& records, std::size_t chunk_bytes = 64 * 1024) {
        std::map<Labels, Open> open;  // the chunk each stream is filling
        for (std::size_t i = 0; i < records.size(); ++i) {
            Open& chunk = open[records[i].labels];
            chunk.lines.push_back(records[i].line);
            chunk.ids.push_back(static_cast<int>(i));
            chunk.bytes += records[i].line.size() + 1;
            if (chunk.bytes >= chunk_bytes) {
                flush(records[i].labels, chunk);
                chunk = {};
            }
        }
        for (const auto& [labels, chunk] : open)
            if (!chunk.lines.empty()) flush(labels, chunk);
    }
    std::size_t streams() const { return streams_.size(); }
    std::size_t chunks() const {
        std::size_t n = 0;
        for (const auto& [labels, chunks] : streams_) n += chunks.size();
        return n;
    }
    /// Size of the compressed data.
    i64 chunk_bytes() const {
        i64 n = 0;
        for (const auto& [labels, chunks] : streams_)
            for (const Chunk& c : chunks) n += static_cast<i64>(c.data.size());
        return n;
    }
    /// Per stream: the text of its labels, plus an assumed 10 bytes each; per chunk: an assumed 32-byte
    /// reference (object key, time range, size).
    i64 index_bytes() const {
        std::size_t n = 32 * chunks();
        for (const auto& [labels, chunks] : streams_)
            for (const auto& [name, value] : labels) n += name.size() + value.size() + 10;
        return static_cast<i64>(n);
    }
    struct Result {
        LineIds ids;
        int chunks = 0;   ///< fetched
        i64 scanned = 0;  ///< bytes decompressed and searched
    };
    /// {selector} |= needle
    Result query(const Labels& selector, const std::string& needle) const {
        Result out;
        for (const auto& [labels, chunks] : streams_) {
            if (!std::includes(labels.begin(), labels.end(), selector.begin(), selector.end()))
                continue;  // not every wanted label
            for (const Chunk& c : chunks) {
                const std::string text = decompress(c.data);
                ++out.chunks;
                out.scanned += static_cast<i64>(text.size());
                const Strings lines = split(text, "\n");
                for (std::size_t k = 0; k < lines.size(); ++k)
                    if (contains(lines[k], needle)) out.ids.push_back(c.ids[k]);
            }
        }
        std::sort(out.ids.begin(), out.ids.end());
        return out;
    }

  private:
    struct Open {
        Strings lines;
        LineIds ids;
        std::size_t bytes = 0;
    };
    struct Chunk {
        std::string data;  // compressed
        LineIds ids;
    };
    void flush(const Labels& labels, const Open& chunk) {
        streams_[labels].push_back({compress(join(chunk.lines, "\n")), chunk.ids});
    }
    std::map<Labels, std::vector<Chunk>> streams_;
};

// ---------------------------------------------------------------- the bill

struct StorageCost {
    double raw_gb, full_text, label_only;  ///< GB, and US dollars a month
};
/// Steady-state storage bill for `retention_days` of logs.
///   Full-text: compressed source + inverted index on SSD, 2 copies (primary + replica), disks kept 70%
///   full (headroom for merges and surges): the hot tier.
///   Label-only: compressed chunks on object storage (durability is the store's job), index ~0.
/// Prices are ASSUMPTIONS, the repo's canonical ones: network block SSD $0.08/GB-month
/// (principal/cost_model.hpp) and object storage $0.023/GB-month (interviews/README.md).
/// Compute (ingest, indexing, queries) is not included.
inline StorageCost monthly_storage_cost(double raw_tb_per_day, int retention_days, double compression,
                                        double index_ratio) {
    const double ssd_per_gb = 0.08, object_per_gb = 0.023, replicas = 2, fill = 0.7;
    const double raw_gb = raw_tb_per_day * 1000 * retention_days;
    return {raw_gb, raw_gb * (1 / compression + index_ratio) * replicas / fill * ssd_per_gb,
            raw_gb / compression * object_per_gb};
}

}  // namespace observability
