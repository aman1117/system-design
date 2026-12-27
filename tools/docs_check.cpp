/// Docs check: the Markdown of this repository is learning material, so broken links, missing
/// answers, formulas that GitHub cannot show or half-written sections are bugs. It checks:
///   1. links, images and anchors, also those into the ml and math repositories when they are
///      cloned next to this one; commands (./run ...) and file names exist
///   2. formulas are written so that GitHub shows them as maths (rules in tools/markdown.hpp);
///      code fences and <details> are balanced; no placeholders; Mermaid labels are quoted
///   3. module READMEs: required sections, >= 25 tagged and answered interview questions with a
///      follow-up, >= 5 case studies with sources, >= 8 exercises, >= 5 figures, no orphan images,
///      sequential section numbers
///   4. interview design docs: sections 0-15, >= 8 answered follow-ups, >= 2 Mermaid diagrams
///
///     ./run tools/docs_check                      whole repository
///     ./run tools/docs_check caching interviews   just these folders
///     ./run tools/docs_check --need-siblings      fail if the other repositories are missing (CI)
#include <numeric>
#include <regex>

#include "common/args.hpp"
#include "common/check.hpp"
#include "tools/markdown.hpp"
#include "tools/modules.hpp"

using namespace lab;

namespace {

std::vector<std::string> matches(const std::string& text, const std::string& pattern) {
    std::vector<std::string> out;
    const std::regex re(pattern);
    for (const std::string& line : split_lines(text)) {
        std::smatch m;
        if (std::regex_search(line, m, re)) out.push_back(m.size() > 1 ? m[1].str() : m[0].str());
    }
    return out;
}
std::vector<int> numbered_sections(const md::Doc& d) {
    std::vector<int> out;
    for (const std::string& n : matches(join(d.prose, "\n"), "^## (\\d+)\\. ")) out.push_back(std::stoi(n));
    return out;
}

std::vector<std::string> module_problems(const std::string& module, const md::Doc& d) {
    std::vector<std::string> out;
    const auto say = [&](const std::string& m) { out.push_back(d.path + ": " + m); };
    const std::string text = d.text();
    const auto secs = md::sections(d);
    for (const char* need : {"Files", "Case studies", "Principal-level lens", "Interview check", "Exercises", "Resources"})
        if (!md::find_section(secs, need)) say(std::string("missing section containing '") + need + "'");
    if (!contains(text, "### Suggested order")) say("missing '### Suggested order'");

    if (const std::string* iq = md::find_section(secs, "Interview check")) {
        if (count_of(*iq, "<details>") < 25) say(f("interview check has {} answers (< 25)", count_of(*iq, "<details>")));
        int untagged = 0;
        for (const std::string& q : matches(*iq, "^\\d+\\. (.*)$")) untagged += !(q.starts_with("[Senior] ") || q.starts_with("[Staff] ") || q.starts_with("[Principal] "));
        if (untagged) say(f("{} interview questions without a [Senior]/[Staff]/[Principal] tag", untagged));
        int silent = 0;
        for (std::size_t p = iq->find("<details>"); p != std::string::npos; p = iq->find("<details>", p + 1))
            silent += !contains(iq->substr(p, iq->find("</details>", p) - p), "**Follow-up:**");
        if (silent) say(f("{} interview answers without a '**Follow-up:**' probe", silent));
    }
    if (const std::string* cs = md::find_section(secs, "Case studies")) {
        const auto blocks = split("\n" + *cs, "\n### ");
        if (blocks.size() < 6) say(f("only {} case studies (< 5)", blocks.size() - 1));
        static const std::vector<std::string> labels = {"\\*\\*Context:\\*\\*", "\\*\\*Problem:\\*\\*", "\\*\\*What [^*]{0,30}(did|happened)[^*]{0,50}:\\*\\*", "\\*\\*Trade-off[^*]{0,30}:\\*\\*",
                                                        "\\*\\*Lesson for your interviews:\\*\\*", "\\*\\*Source:\\*\\*"};
        for (std::size_t i = 1; i < blocks.size(); ++i)
            for (const std::string& label : labels)
                if (matches(replace_all(blocks[i], "\n", " "), label).empty()) say("case study '" + utf8_prefix(split_lines(blocks[i])[0], 50) + "' has no " + replace_all(label, "\\", "") + " label");
    }
    if (const std::string* ex = md::find_section(secs, "Exercises"))
        if (const auto n = matches(*ex, "^\\d+\\. ").size(); n < 8) say(f("only {} exercises (< 8)", n));
    const std::vector<int> nums = numbered_sections(d);
    for (std::size_t i = 0; i < nums.size(); ++i)
        if (nums[i] != static_cast<int>(i) + 1) {
            say("section numbers are not sequential");
            break;
        }

    std::set<std::string> shown, on_disk;
    for (const md::Link& l : md::links(d))
        if (l.image && l.target.starts_with("images/")) shown.insert(l.target.substr(7));
    if (md::fs::exists(repo_path(module + "/images")))
        for (const auto& e : md::fs::directory_iterator(repo_path(module + "/images"))) on_disk.insert(e.path().filename().string());
    if (shown.size() < 5) say(f("only {} figures (< 5)", shown.size()));
    for (const std::string& i : on_disk)
        if (!shown.count(i)) say("image not shown in the README: images/" + i);
    if (count_of(text, "**What to look at:**") < shown.size()) say("a figure has no '**What to look at:**' paragraph");
    if (count_of(text, "```mermaid") < 2) say("fewer than 2 Mermaid diagrams");
    return out;
}

std::vector<std::string> interview_problems(const md::Doc& d) {
    std::vector<std::string> out;
    const auto say = [&](const std::string& m) { out.push_back(d.path + ": " + m); };
    std::vector<int> want(16);
    std::iota(want.begin(), want.end(), 0);
    if (numbered_sections(d) != want) say("interview sections should be 0 to 15, got " + repr(numbered_sections(d)));
    const auto secs = md::sections(d);
    const std::string* fu = md::find_section(secs, "Follow-up");
    if (!fu || count_of(*fu, "<details>") < 8) say("fewer than 8 answered follow-up questions");
    if (count_of(d.text(), "```mermaid") < 2) say("fewer than 2 Mermaid diagrams");
    if (!contains(d.text(), "**Asked at:**")) say("missing '**Asked at:**' header block");
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Check every Markdown file: links, formulas, commands, required sections.");
    const bool need = args.flag("--need-siblings", "fail when ../ml or ../math is missing");
    const std::vector<std::string> folders = args.positional("folder ...", "only these folders");
    args.done();

    md::Linter lint;
    lint.self = "system-design";
    lint.siblings = {"ml", "math"};
    Checks checks("Docs");
    std::vector<std::string> problems;
    for (const std::string& path : md::files(folders)) {
        const md::Doc d = md::Doc::load(path);
        std::vector<std::string> found = lint.check(d);
        const auto parts = split(path, "/");
        if (parts.size() == 2) {
            const bool module = std::find(MODULES.begin(), MODULES.end(), parts[0]) != MODULES.end();
            const bool design = parts[0] == "interviews" && std::isdigit(static_cast<unsigned char>(parts[1][0]));
            const auto more = module && parts[1] == "README.md" ? module_problems(parts[0], d) : design ? interview_problems(d) : std::vector<std::string>{};
            found.insert(found.end(), more.begin(), more.end());
        }
        checks.report(path, found.empty(), found.empty() ? "" : f("{} problem(s)", found.size()));
        problems.insert(problems.end(), found.begin(), found.end());
    }
    for (const std::string& p : problems) print("    - {}", std::string_view(p));
    print("\n{} links into ml and math checked{}", lint.sibling_links, lint.skipped_links ? f(", {} skipped (repository not cloned next to this one)", lint.skipped_links) : "");
    if (need) checks.report("the ml and math repositories are available", lint.skipped_links == 0);
    return checks.finish();
}
