/// Build case_studies/README.md: an index of every real-world case study in the repository.
///
/// Each concept module's README has a "Case studies" section of "### <Company/System>: <what>"
/// entries, each ending with a "**Lesson for your interviews:**" line. This program collects them
/// (module by module and company by company) and lists the sections of case_studies/postmortems.md
/// and case_studies/architectures.md, so the index never drifts from the modules.
///
/// Run it after editing any module's case studies:
///     ./run tools/case_index
#include <regex>

#include "common/check.hpp"
#include "tools/markdown.hpp"
#include "tools/modules.hpp"

using namespace lab;

namespace {

const std::map<std::string, std::string> TITLES = {
    {"estimation", "Estimation"}, {"networking", "Networking"}, {"api_design", "API design"}, {"storage_engines", "Storage engines"},
    {"databases", "Databases"}, {"caching", "Caching"}, {"partitioning", "Partitioning"}, {"replication", "Replication"},
    {"consensus", "Consensus"}, {"messaging", "Messaging"}, {"stream_processing", "Stream processing"}, {"reliability", "Reliability"},
    {"observability", "Observability"}, {"security", "Security"}, {"probabilistic", "Probabilistic data structures"},
    {"search_geo", "Search and geo"}, {"blob_storage", "Blob storage"}, {"architecture", "Architecture"}, {"principal", "Principal"}};

struct Case {
    std::string title, anchor, lesson;
};

/// Markdown links and bold removed, whitespace collapsed.
std::string plain(const std::string& text) {
    const std::string s = std::regex_replace(replace_all(text, "**", ""), std::regex("\\[([^\\]]+)\\]\\([^)]+\\)"), "$1");
    return join(split(s), " ");
}

std::vector<Case> cases_of(const std::string& module) {
    const md::Doc d = md::Doc::load(module + "/README.md");
    std::vector<Case> out;
    bool inside = false;
    std::size_t next = 0;
    const auto heads = md::headings(d);
    for (std::size_t i = 0; i < d.prose.size(); ++i) {
        if (next < heads.size() && heads[next].line == static_cast<int>(i) + 1) {
            const md::Heading& h = heads[next++];
            if (h.level == 2) inside = contains(lower(h.text), "case studies");
            else if (h.level == 3 && inside) out.push_back({h.text, h.anchor, ""});
            continue;
        }
        const std::string& l = d.prose[i];
        const auto p = l.find("**Lesson for your interviews");
        if (!inside || out.empty() || p == std::string::npos) continue;
        std::string lesson = l.substr(l.find("**", p + 2) + 2);
        for (std::size_t j = i + 1; j < d.prose.size() && !strip(d.prose[j]).empty(); ++j) {
            const std::string t = lstrip(d.prose[j]);
            if (t.starts_with("- ") || t.starts_with("**") || t.starts_with("#")) break;
            lesson += " " + d.prose[j];
        }
        out.back().lesson = lstrip(plain(lesson), " -:.");
    }
    return out;
}

/// The "## 12. Title" sections of a long-form file.
std::vector<md::Heading> numbered(const std::string& path) {
    std::vector<md::Heading> out;
    for (const md::Heading& h : md::headings(md::Doc::load(path)))
        if (h.level == 2 && std::isdigit(static_cast<unsigned char>(h.text[0])) && contains(h.text, ". ")) out.push_back(h);
    return out;
}

/// The company a case study is about, taken from the start of its title.
std::string company(const std::string& title) {
    std::string head = std::regex_replace(title, std::regex("^\\d+(\\.\\d+)*\\s+"), "");
    head = std::regex_replace(head, std::regex("^(Outage|Postmortem|Breach|Incident|Supply chain):\\s*"), "");
    head = std::regex_replace(head, std::regex("^the\\s+", std::regex::icase), "");
    static const std::vector<std::pair<std::string, std::string>> groups = {
        {"Cloudbleed", "Cloudflare"}, {"Cloudflare", "Cloudflare"}, {"Certificate Transparency", "Google"}, {"xz utils", "Open source (xz utils)"},
        {"Metastable failures", "Research (HotOS 2021)"}, {"Capital One", "Capital One"}, {"Equifax", "Equifax"}};
    for (const auto& [word, name] : groups)
        if (contains(head, word)) return name;
    static const std::map<std::string, std::string> alias = {
        {"aws", "Amazon / AWS"}, {"amazon", "Amazon / AWS"}, {"facebook", "Meta (Facebook)"}, {"meta", "Meta (Facebook)"},
        {"postgresql", "PostgreSQL"}, {"basho", "Riak"}, {"datadog", "Datadog"}, {"vitess", "YouTube / Vitess"}, {"etcd", "etcd / Kubernetes"},
        {"google's", "Google"}, {"flexcoin", "Flexcoin / Poloniex"}, {"metastable", "Research"}, {"security", "Industry-wide"},
        {"bitcoin", "Bitcoin"}, {"knight", "Knight Capital"}, {"stack", "Stack Overflow"}, {"foursquare's", "Foursquare"}};
    std::vector<std::string> words;
    std::string w;
    for (const char c : head + " ") {
        if (std::isalnum(static_cast<unsigned char>(c)) || std::string("_'.-").find(c) != std::string::npos || static_cast<unsigned char>(c) >= 0x80) w += c;
        else if (!w.empty()) words.push_back(w), w.clear();
    }
    if (words.empty()) return head;
    if (lower(words[0]) == "apache" && words.size() > 1) return words[1];
    const auto it = alias.find(lower(words[0]));
    return it == alias.end() ? words[0] : it->second;
}

}  // namespace

int main() {
    std::map<std::string, std::vector<Case>> cases;
    std::size_t total = 0;
    for (const std::string& m : MODULES) cases[m] = cases_of(m), total += cases[m].size();
    const auto pm = numbered("case_studies/postmortems.md"), arch = numbered("case_studies/architectures.md");

    std::string o = "# Case studies: real systems, real outages\n\n";
    o += f("Every concept in this repo is tied to how real companies built or broke it. This page indexes all **{} case studies** from the {} modules, plus two long-form collections:\n\n", total, MODULES.size());
    o += f("- [`postmortems.md`](postmortems.md): {} famous public outages, analysed (timeline, root cause, why it got worse, what changed, the concept, the lesson).\n", pm.size());
    o += f("- [`architectures.md`](architectures.md): {} real architectures end to end, showing how the mechanisms from the modules combine into whole systems.\n\n", arch.size());
    o += "> Generated by `./run tools/case_index` from the modules' \"Case studies\" sections. Edit the module, then re-run the program; don't edit this file by hand.\n\n"
         "## How to use case studies in an interview\n\n"
         "Interviewers at staff level and above listen for *grounded* judgement: you know how a mechanism behaves in production, not just its name. Use a case study in one sentence, at the moment it supports a "
         "decision, then return to your design:\n\n"
         "- **Justify a choice:** \"I'd use leases on cache fills; Facebook's memcache paper shows the stale-set race is real at scale.\"\n"
         "- **Name a failure mode:** \"Retries need a budget; AWS's December 2021 outage was made worse by retry storms on an internal network.\"\n"
         "- **Show the evolution path:** \"Start with one Postgres and shard later on a tenant key, the way Notion and Figma did when a single primary ran out of headroom.\"\n\n"
         "Don't narrate the story; state the lesson. Each entry below gives you the lesson line.\n\n## Contents\n\n";
    for (const std::string& m : MODULES) o += f("- [{}](#{}) ({})\n", TITLES.at(m), md::slug(TITLES.at(m)), cases[m].size());
    o += "- [Postmortems](#postmortems)\n- [Architectures](#architectures)\n- [By company](#by-company)\n\n";
    for (const std::string& m : MODULES) {
        o += f("## {}\n\nFrom [`{}/`](../{}/):\n\n| Case study | Lesson for your interviews |\n|---|---|\n", TITLES.at(m), m, m);
        for (const Case& c : cases[m]) o += f("| [{}](../{}/README.md#{}) | {} |\n", c.title, m, c.anchor, c.lesson.empty() ? "(see the module)" : replace_all(c.lesson, "|", "\\|"));
        o += "\n";
    }
    o += "## Postmortems\n\nFull analyses in [`postmortems.md`](postmortems.md):\n\n";
    for (const auto& h : pm) o += f("- [{}](postmortems.md#{})\n", h.text, h.anchor);
    o += "\n## Architectures\n\nEnd-to-end walkthroughs in [`architectures.md`](architectures.md):\n\n";
    for (const auto& h : arch) o += f("- [{}](architectures.md#{})\n", h.text, h.anchor);

    Dict<std::string, std::vector<std::string>> by_company;
    for (const std::string& m : MODULES)
        for (const Case& c : cases[m]) by_company[company(c.title)].push_back(f("[{}](../{}/README.md#{})", TITLES.at(m), m, c.anchor));
    std::vector<std::pair<std::string, std::vector<std::string>>> rows(by_company.begin(), by_company.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.second.size() != b.second.size() ? a.second.size() > b.second.size() : lower(a.first) < lower(b.first);
    });
    o += "\n## By company\n\nThe same company often appears in several modules: read them together to see one system from several angles.\n\n| Company / system | Case studies |\n|---|---|\n";
    for (const auto& [name, where] : rows) o += f("| {} | {} |\n", name, join(where, "; "));
    write_file(repo_path("case_studies/README.md"), o);
    print("wrote case_studies/README.md: {} module case studies, {} postmortems, {} architectures, {} companies", total, pm.size(), arch.size(), rows.size());
}
