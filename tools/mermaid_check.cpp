/// Mermaid check: parse every ```mermaid block with the real Mermaid parser (the library GitHub
/// draws the diagrams with), so that a diagram can never silently turn into an error box.
///
/// Mermaid only exists as a JavaScript library, so this program hands the diagrams to Node.js with
/// the few lines of JavaScript below. It downloads the pinned library once into tools/.cache/. CI runs
/// it in its own job; it is not part of `./run checks`, which needs nothing but a C++ compiler.
///
///     ./run tools/mermaid_check
#include "common/check.hpp"
#include "common/json.hpp"
#include "common/process.hpp"
#include "tools/markdown.hpp"

using namespace lab;

/// node parse.js <mermaid.min.js> <blocks.json> prints {"n": N, "errs": [...]} as one JSON line. The library is
/// made for a browser: a few empty DOM functions are enough to load it. DOMPurify, which cleans labels when a
/// diagram is drawn, needs a real DOM; parsing does not depend on it, so its two methods do nothing here.
const char* const PARSER = R"js(
const fs = require("fs");
const vm = require("vm");

globalThis.window = globalThis;
globalThis.addEventListener = () => {};
globalThis.navigator = { userAgent: "node" };
globalThis.document = {
  createElement: () => ({ setAttribute() {}, style: {}, appendChild() {}, getElementsByTagName: () => [] }),
  querySelector: () => null,
  querySelectorAll: () => [],
  getElementById: () => null,
  body: {},
  documentElement: { style: {} },
};

let src = fs.readFileSync(process.argv[2], "utf8");
src = src.split("ao.addHook(").join("(ao.addHook||(()=>{}))(")
         .split("ao.sanitize(").join("(ao.sanitize||(x=>x))(");
vm.runInThisContext(src);
const mermaid = globalThis.mermaid;
mermaid.initialize({ startOnLoad: false });

const blocks = JSON.parse(fs.readFileSync(process.argv[3], "utf8"));
(async () => {
  const errs = [];
  for (const b of blocks) {
    try {
      await mermaid.parse(b.code);
    } catch (e) {
      errs.push({ file: b.file, line: b.line, err: String((e && e.message) || e).slice(0, 400) });
    }
  }
  console.log(JSON.stringify({ n: blocks.length, errs }));
})();
)js";

int main() {
    const std::string version = "11.17.2";
    const std::string cache = repo_path("tools/.cache"), bundle = cache + "/mermaid-" + version + ".min.js";
    if (run_program({"node", "--version"}).exit_code != 0) {
        print("Node.js not found: install it to run the Mermaid check");
        return 1;
    }
    if (!file_exists(bundle)) {
        md::fs::create_directories(cache);
        const std::string url = "https://cdn.jsdelivr.net/npm/mermaid@" + version + "/dist/mermaid.min.js";
        print("downloading mermaid {} ...", version);
        const RunResult r = run_program({"curl", "--fail", "--silent", "--show-error", "--location", "--output", bundle, url});
        if (r.exit_code != 0) {
            md::fs::remove(bundle);
            print("{}", std::string_view(r.output));
            return 1;
        }
    }
    Json blocks = Json::array();
    std::set<std::string> with_diagrams;
    for (const std::string& path : md::files())
        for (const md::Fence& f : md::Doc::load(path).fences)
            if (f.language == "mermaid") {
                blocks.push_back(Json::object({{"file", path}, {"line", f.line}, {"code", join(f.content, "\n")}}));
                with_diagrams.insert(path);
            }
    const std::string input = cache + "/blocks.json", parser = cache + "/parse.js";
    write_file(input, blocks.dump());
    write_file(parser, PARSER);

    Checks checks("Mermaid");
    const RunResult r = run_program({"node", parser, bundle, input});
    const auto lines = split_lines(strip(r.output));
    if (lines.empty() || !lines.back().starts_with("{")) {
        print("the parser did not run:\n{}", std::string_view(r.output));
        return 1;
    }
    const Json result = Json::parse(lines.back());
    const auto& errors = result["errs"].items();
    checks.report(f("{} Mermaid diagrams in {} files parse with mermaid {}", result["n"].integer(), with_diagrams.size(), version), errors.empty(), f("{} errors", errors.size()));
    for (const Json& e : errors) print("    - {}:{}: {}", e["file"].str(), e["line"].integer(), utf8_prefix(replace_all(e["err"].str(), "\n", " | "), 300));
    return checks.finish();
}
