/// Build mode: implement the core of a module yourself, graded by the module's own check.
///
/// Reading finished code is not the same as building it. `start` copies a module's C++ files into
/// mine/<module>/ and replaces the bodies of its core functions with a line that throws, keeping
/// each signature and the comment above it. You fill them in; `check` compiles the module's
/// *_check programs against YOUR copy and runs them: the same brute-force comparisons, invariants
/// and negative controls that prove the reference implementation right.
///
///     ./run tools/build_mode list [module]             every module's build targets
///     ./run tools/build_mode start consensus           blank all of consensus's targets
///     ./run tools/build_mode start caching policies.hpp:LRU.access     blank just one function
///     ./run tools/build_mode check consensus           progress, then grade mine/consensus/
///     ./run tools/build_mode hint caching policies.hpp:LRU.access      reference body of ONE target
///     ./run tools/build_mode verify [module ...]       for maintainers: prove that every target is
///                                                      graded (blanking it makes the check fail)
///
/// The comment above each target is its contract: inputs, outputs, invariants, and which check
/// grades it. A blanked function throws when it is called, so with several of them the check stops
/// at the first one it reaches: to be graded one function at a time, `start` with a single target.
/// Work in mine/ is yours: commit it to your fork. `start` refuses to overwrite an existing
/// mine/<module>/ unless you pass --force (which deletes your work there).
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <optional>
#include <random>
#include <thread>

#include "common/args.hpp"
#include "common/json.hpp"
#include "common/parallel.hpp"
#include "common/process.hpp"
#include "common/text.hpp"
#include "tools/build_targets.hpp"
#include "tools/modules.hpp"

using namespace lab;
namespace fs = std::filesystem;

namespace {

const std::string MANIFEST = "build_mode.json";

[[noreturn]] void stop(const std::string& why) {
    print("{}", std::string_view(why));
    std::exit(1);
}

/// Skip a comment, string or character literal that starts at i; otherwise return i.
std::size_t skip_token(const std::string& s, std::size_t i) {
    if (s.compare(i, 2, "//") == 0) return std::min(s.find('\n', i), s.size());
    if (s.compare(i, 2, "/*") == 0) return std::min(s.find("*/", i + 2), s.size() - 2) + 2;
    if (s.compare(i, 2, "R\"") == 0 && (i == 0 || !std::isalnum(static_cast<unsigned char>(s[i - 1])))) {
        const std::size_t open = s.find('(', i);
        const std::string close = ")" + s.substr(i + 2, open - i - 2) + "\"";
        return std::min(s.find(close, open), s.size()) + close.size();
    }
    if (s[i] == '"' || (s[i] == '\'' && !(i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1]))))) {
        const char q = s[i];
        for (++i; i < s.size() && s[i] != q; ++i)
            if (s[i] == '\\') ++i;
        return i + 1;
    }
    return i;
}
/// Position just after the bracket that closes the one at i.
std::size_t matching(const std::string& s, std::size_t i, char open, char close) {
    for (int depth = 0; i < s.size();) {
        const std::size_t j = skip_token(s, i);
        if (j != i) {
            i = j;
            continue;
        }
        if (s[i] == open) ++depth;
        else if (s[i] == close && --depth == 0) return i + 1;
        ++i;
    }
    stop("unbalanced " + std::string(1, open));
}
bool word_at(const std::string& s, std::size_t i, const std::string& w) {
    const auto part = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    return s.compare(i, w.size(), w) == 0 && (i == 0 || !part(s[i - 1])) && (i + w.size() >= s.size() || !part(s[i + w.size()]));
}

struct Span {
    std::size_t begin = 0, open = 0, close = 0;  // start of the declaration, '{' and '}' of the body
};
/// The definition of `function` or `Class.function` in C++ source.
std::optional<Span> find_function(const std::string& s, const std::string& qualified) {
    const auto parts = split(qualified, ".");
    std::size_t from = 0, to = s.size();
    for (std::size_t k = 0; k + 1 < parts.size(); ++k) {  // narrow the search to the class body
        bool found = false;
        for (std::size_t i = from; i < to && !found;) {
            const std::size_t j = skip_token(s, i);
            if (j != i) {
                i = j;
                continue;
            }
            if (word_at(s, i, parts[k])) {
                std::size_t b = i;
                while (b > 0 && s[b - 1] == ' ') --b;
                const bool head = (b >= 5 && s.compare(b - 5, 5, "class") == 0) || (b >= 6 && s.compare(b - 6, 6, "struct") == 0);
                const std::size_t brace = s.find_first_of("{;", i);
                if (head && brace < to && s[brace] == '{') {
                    from = brace + 1, to = matching(s, brace, '{', '}') - 1;
                    found = true;
                    break;
                }
            }
            ++i;
        }
        if (!found) return std::nullopt;
    }
    for (std::size_t i = from; i < to;) {
        const std::size_t j = skip_token(s, i);
        if (j != i) {
            i = j;
            continue;
        }
        if (s[i] == '{') {
            // Look inside namespaces only: bodies of other functions and classes are skipped.
            const std::size_t line = s.rfind('\n', i) == std::string::npos ? 0 : s.rfind('\n', i) + 1;
            if (parts.size() == 1 && lstrip(s.substr(line, i - line)).starts_with("namespace")) ++i;
            else i = matching(s, i, '{', '}');
            continue;
        }
        if (word_at(s, i, parts.back())) {
            const std::size_t paren = s.find_first_not_of(' ', i + parts.back().size());
            if (paren != std::string::npos && s[paren] == '(') {
                std::size_t e = matching(s, paren, '(', ')');
                while (e < to && s[e] != '{' && s[e] != ';' && s[e] != '=') {
                    const std::size_t t = skip_token(s, e);
                    e = t == e ? e + 1 : t;
                }
                if (e < to && s[e] == '{') {
                    std::size_t b = s.rfind('\n', i);
                    return Span{b == std::string::npos ? 0 : b + 1, e, matching(s, e, '{', '}') - 1};
                }
            }
        }
        ++i;
    }
    return std::nullopt;
}

/// The /// comment directly above a definition.
std::vector<std::string> contract(const std::string& s, const Span& f) {
    std::vector<std::string> above = split_lines(s.substr(0, f.begin)), out;
    while (!above.empty() && (strip(above.back()).starts_with("///") || strip(above.back()).starts_with("template"))) {
        if (strip(above.back()).starts_with("///")) out.insert(out.begin(), above.back());
        above.pop_back();
    }
    return out;
}

struct Target {
    std::string file, function;
};
Target parse(const std::string& module, const std::string& spec) {
    const auto c = spec.find(':');
    if (c == std::string::npos || !file_exists(repo_path(module + "/" + spec.substr(0, c))))
        stop("bad target '" + spec + "': expected <file.hpp>:<function or Class.function>; see ./run tools/build_mode list " + module);
    const Target t{spec.substr(0, c), spec.substr(c + 1)};
    if (!find_function(read_file(repo_path(module + "/" + t.file)), t.function))
        stop("bad target '" + spec + "': " + t.file + " has no function " + t.function + "; see ./run tools/build_mode list " + module);
    return t;
}
std::string stub(const std::string& module, const std::string& function) {
    return "build mode: implement " + function + " (see " + module + "/README.md)";
}
void blank(const std::string& path, const std::string& module, const std::string& function) {
    std::string s = read_file(path);
    const Span f = *find_function(s, function);
    const std::size_t line = s.rfind('\n', f.open) + 1;
    const std::string indent = s.substr(line, s.find_first_not_of(' ', line) - line);
    s.replace(f.open, f.close + 1 - f.open, "{\n" + indent + "    throw std::logic_error(\"" + stub(module, function) + "\");\n" + indent + "}");
    if (!contains(s, "#include <stdexcept>")) s.insert(s.find("#include"), "#include <stdexcept>\n");
    write_file(path, s);
}
bool still_blank(const std::string& path, const std::string& module, const std::string& function) {
    return contains(read_file(path), stub(module, function));
}

void copy_module(const std::string& module, const fs::path& to) {
    fs::create_directories(to);
    for (const auto& e : fs::directory_iterator(repo_path(module)))
        if (e.path().extension() == ".hpp" || e.path().extension() == ".cpp") fs::copy_file(e.path(), to / e.path().filename(), fs::copy_options::overwrite_existing);
}

struct Graded {
    bool ok = true;
    std::string output;
};
/// Compile and run the module's *_check programs from `root`/<module>. Its headers win over the
/// repository's because `root` comes first on the include path.
Graded grade(const std::string& module, const fs::path& root) {
    Graded g;
    const Json how = Json::parse(read_file((fs::path(self_path()).parent_path().parent_path() / "compile.json").string()));
    std::vector<fs::path> checks;
    for (const auto& e : fs::directory_iterator(root / module))
        if (e.path().filename().string().ends_with("_check.cpp")) checks.push_back(e.path());
    std::sort(checks.begin(), checks.end());
    for (const fs::path& c : checks) {
        const fs::path exe = root / module / (c.stem().string() + ".exe");
        std::vector<std::string> cmd = {how["compiler"].str()};
        for (const Json& x : how["flags"].items()) cmd.push_back(x.str());
        const bool msvc = how["msvc"].boolean();
        cmd.push_back((msvc ? "/I" : "-I") + root.string());
        cmd.push_back((msvc ? "/I" : "-I") + repo_path());
        cmd.push_back(c.string());
        cmd.push_back(how["library"].str());
        if (msvc) cmd.push_back("/Fe:" + exe.string()), cmd.push_back("/Fo:" + (root / module / "").string());
        else cmd.push_back("-o"), cmd.push_back(exe.string());
        for (const Json& x : how["link"].items()) cmd.push_back(x.str());
        const RunResult built = run_program(cmd);
        if (built.exit_code != 0) {
            g.ok = false;
            g.output += c.filename().string() + " does not compile:\n" + built.output;
            continue;
        }
        const RunResult r = run_program({exe.string()}, repo_path(), 600);
        g.ok &= r.exit_code == 0;
        g.output += r.output;
        if (r.exit_code != 0 && r.output.empty()) g.output += f("{} stopped with exit code {}\n", c.filename().string(), r.exit_code);
    }
    return g;
}

const std::vector<std::string>& targets_of(const std::string& module) {
    const auto it = BUILD_TARGETS.find(module);
    if (it == BUILD_TARGETS.end()) stop("unknown module " + module + "; choose from " + join(MODULES, ", "));
    return it->second;
}

int list(const std::vector<std::string>& modules) {
    for (const std::string& m : modules.empty() ? MODULES : modules) {
        print("{}:", m);
        for (const std::string& t : targets_of(m)) print("    {}", t);
    }
    return 0;
}

int start(const std::string& module, std::vector<std::string> specs, bool force) {
    if (specs.empty()) specs = targets_of(module);
    targets_of(module);
    std::vector<Target> todo;
    for (const std::string& s : specs) todo.push_back(parse(module, s));  // fail before touching anything
    const fs::path to = repo_path("mine/" + module);
    if (fs::exists(to) && !force) stop("mine/" + module + " exists; pass --force to start over (this deletes your work in it)");
    fs::remove_all(to);
    copy_module(module, to);
    for (const Target& t : todo) blank((to / t.file).string(), module, t.function);
    write_file((to / MANIFEST).string(), Json::object({{"module", module}, {"targets", Json(specs)}}).pretty());
    print("mine/{}/ is ready. Implement these (the comment above each one is its contract), then run\n./run tools/build_mode check {}", module, module);
    for (const Target& t : todo) print("    mine/{}/{}  {}", module, t.file, t.function);
    if (todo.size() > 1) print("Tip: a blanked function throws, so the check stops at the first one it reaches. To be graded\none function at a time, start with a single target.");
    return 0;
}

int check(const std::string& module) {
    const fs::path folder = repo_path("mine/" + module);
    if (!fs::exists(folder / MANIFEST)) stop("no build in progress for " + module + ": run ./run tools/build_mode start " + module + " first");
    const Json manifest = Json::parse(read_file((folder / MANIFEST).string()));
    int left = 0;
    std::string lines;
    for (const Json& j : manifest["targets"].items()) {
        const std::string spec = j.str();
        const bool todo = still_blank((folder / spec.substr(0, spec.find(':'))).string(), module, spec.substr(spec.find(':') + 1));
        left += todo;
        lines += f("    {} {}\n", todo ? "[ ]" : "[x]", spec);
    }
    const auto n = static_cast<int>(manifest["targets"].size());
    print("Targets implemented: {}/{}", n - left, n);
    out("{}", lines);
    const Graded g = grade(module, repo_path("mine"));
    print("{}", std::string_view(g.output));
    if (g.ok && left == 0) print("Your {}: PASSED, every check holds for your implementation", module);
    else if (left) print("Your {}: not done, {} target(s) still blank", module, left);
    else print("Your {}: FAILED: read the FAIL lines above; each names the property your code breaks", module);
    return g.ok && left == 0 ? 0 : 1;
}

int hint(const std::string& module, const std::vector<std::string>& specs) {
    if (specs.empty()) stop("name the target you are stuck on, e.g. ./run tools/build_mode hint " + module + " " + targets_of(module)[0]);
    for (const std::string& spec : specs) {
        const Target t = parse(module, spec);
        const std::string s = read_file(repo_path(module + "/" + t.file));
        const Span f = *find_function(s, t.function);
        print("// {}/{}  {}", module, t.file, t.function);
        print("{}\n", std::string_view(s).substr(f.begin, f.close + 1 - f.begin));
    }
    return 0;
}

/// Every target must be graded: the untouched copy passes, and each blanked target makes the
/// module's check fail. Every target must also state its contract, since that is all a learner sees.
int verify(std::vector<std::string> modules) {
    if (modules.empty()) modules = MODULES;
    struct Job {
        std::string module, spec, line;
        bool ok = false;
    };
    std::vector<Job> jobs;
    for (const std::string& m : modules) {
        jobs.push_back({m, "", "", false});
        for (const std::string& t : targets_of(m)) jobs.push_back({m, t, "", false});
    }
    const fs::path tmp = fs::temp_directory_path() / ("build_mode_" + std::to_string(std::random_device{}()));
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (int w = 0; w < std::max(1, num_threads() / 2); ++w)
        pool.emplace_back([&] {
            for (std::size_t i; (i = next++) < jobs.size();) {
                Job& j = jobs[i];
                const fs::path root = tmp / std::to_string(i);
                copy_module(j.module, root / j.module);
                if (j.spec.empty()) {
                    j.ok = grade(j.module, root).ok;
                    j.line = f("{:18} reference copy {}", j.module, j.ok ? "passes" : "FAILS");
                } else {
                    const Target t = parse(j.module, j.spec);
                    const std::string src = read_file(repo_path(j.module + "/" + t.file));
                    const bool stated = contract(src, *find_function(src, t.function)).size() >= 2;
                    blank((root / j.module / t.file).string(), j.module, t.function);
                    const Graded g = grade(j.module, root);
                    const bool compiled = !contains(g.output, "does not compile:");
                    j.ok = !g.ok && compiled && stated;
                    j.line = f("    {} blanking {} makes the check fail{}{}", j.ok ? "OK  " : "FAIL", j.spec, compiled ? "" : "  (but the blanked copy does not compile)",
                               stated ? "" : "  (no contract: write a /// comment of at least 2 lines above it)");
                }
                fs::remove_all(root);
            }
        });
    for (std::thread& t : pool) t.join();
    fs::remove_all(tmp);
    bool all = true;
    int n = 0;
    for (const Job& j : jobs) print("{}", std::string_view(j.line)), all &= j.ok, n += !j.spec.empty();
    print("{} targets. Build mode verify {}", n, all ? "PASSED" : "FAILED");
    return all ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    Args args(argc, argv, "Implement the core of a module yourself, graded by the module's own check.");
    const bool force = args.flag("--force", "start over, deleting mine/<module>/");
    std::vector<std::string> words = args.positional("list | start <module> [target ...] | check <module> | hint <module> <target> | verify [module ...]");
    args.done();
    const std::string cmd = words.empty() ? "list" : words[0];
    if (!words.empty()) words.erase(words.begin());
    if (cmd == "list") return list(words);
    if (cmd == "verify") return verify(words);
    if (cmd != "start" && cmd != "check" && cmd != "hint") stop("unknown command " + cmd + "; see --help");
    if (words.empty()) stop("name a module: " + join(MODULES, ", "));
    const std::string module = words[0];
    words.erase(words.begin());
    targets_of(module);
    return cmd == "start" ? start(module, words, force) : cmd == "check" ? check(module) : hint(module, words);
}
