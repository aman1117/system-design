/// Walk through a Zanzibar Check step by step, with the real engine of zanzibar.hpp:
///
///   1. the tuples and the namespace config (userset rewrites) as a graph of relations
///   2. check(doc:readme#viewer, user:carol): every dispatch as it happens, walking
///      doc viewer -> editor -> owner (dead end) -> parent folder -> group:eng -> group:sre -> carol
///   3. the same user opens a second document of that folder: the cache answers the folder's sub-check
///   4. a Leopard index answers "is carol in group:eng?" with one set intersection
///   5. carol's team leaves group:eng: a check at a STALE snapshot still says yes, a check at the zookie
///      of the content write says no (the new-enemy problem)
///
///     ./run security/zanzibar_visual                 (press Enter between the steps)
///     ./run security/zanzibar_visual --no-pause
#include "common/args.hpp"
#include "common/term.hpp"
#include "security/zanzibar.hpp"

using namespace security;

void title(const std::string& text) {
    const std::string line = repeat("═", 92);
    print("\n{}\n  {}\n{}", line, bold(text), line);
}

void box(const std::vector<std::string>& lines) {
    std::size_t width = 0;
    for (const std::string& s : lines) width = std::max(width, utf8_len(s) + 2);
    print("  ┌{}┐", repeat("─", static_cast<i64>(width)));
    for (const std::string& s : lines) print("  │ {}│", ljust(s, width - 1));
    print("  └{}┘", repeat("─", static_cast<i64>(width)));
}

/// Run one check and print every step of the walk, indented by its depth.
void show_check(Zanzibar& z, const std::string& object, const std::string& relation, const std::string& user,
                int at = Zanzibar::LATEST) {
    z.trace = [](int depth, const std::string& text) {
        const bool found = text.ends_with("ALLOW") || text.ends_with("exists") || text.ends_with("True");
        print("  {}├─ {}", repeat("│ ", depth), found ? green(text) : text);
    };
    const int before = z.dispatches;
    const bool allowed = z.check(object, relation, user, at);
    z.trace = nullptr;
    print("\n  => {}   ({} dispatches, {} cache hits so far)", allowed ? green("ALLOW") : red("DENY"),
          z.dispatches - before, z.cache_hits);
}

int main(int argc, char** argv) {
    Args args(argc, argv, "A Zanzibar check, step by step.");
    if (args.flag("--no-pause", "do not wait for Enter between the steps")) no_pause();
    args.done();
    const auto wait = [] { pause("  [Enter] "); };

    TupleStore store;
    const int v1 = store.write({
        "doc:readme#owner@user:alice",
        "doc:readme#parent@folder:handbook",
        "doc:oncall#parent@folder:handbook",
        "folder:handbook#viewer@group:eng#member",
        "group:eng#member@group:sre#member",
        "group:eng#member@user:dave",
        "group:sre#member@user:carol",
    });
    Zanzibar z(DOCS_CONFIG, store, true);

    title("1. Tuples and config: the relation graph Check will walk");
    box({"doc:readme#owner  @ user:alice",
         "doc:readme#parent @ folder:handbook          doc:oncall#parent @ folder:handbook",
         "folder:handbook#viewer @ group:eng#member",
         "group:eng#member @ group:sre#member          group:eng#member @ user:dave", "group:sre#member @ user:carol"});
    print(R"(
  namespace doc / folder:
    owner  = this
    editor = this ∪ owner
    viewer = this ∪ editor ∪ (parent -> viewer)      tuple_to_userset: viewers of my parent

     user:carol ──member──▶ group:sre ──member──▶ group:eng ──viewer──▶ folder:handbook
                                                                              ▲ parent
                                                                         doc:readme)");
    print("\n  All written in one batch at version {} (its zookie).", v1);
    wait();

    title("2. check(doc:readme#viewer, user:carol)");
    print(
        "  Depth-first; each line is one dispatch (an RPC to another server in production;\n"
        "  union branches run in parallel there, so latency ~ the longest chain).\n");
    show_check(z, "doc:readme", "viewer", "user:carol");
    print("\n  carol is never named on the doc: access flows doc -> folder -> eng -> sre -> carol.");
    wait();

    title("3. carol opens doc:oncall, in the same folder: the cache answers the sub-check");
    show_check(z, "doc:oncall", "viewer", "user:carol");
    print(
        "\n  Cache key = (object, relation, user, snapshot). Zanzibar also rounds snapshots to a\n"
        "  coarse granularity so concurrent checks share entries.");
    wait();

    title("4. A Leopard-style index: nested groups flattened offline");
    const LeopardIndex index(store, store.version());
    const auto list = [](const std::set<std::string>& s) { return std::vector<std::string>(s.begin(), s.end()); };
    print("  MEMBER2GROUP(user:carol) = {}", list(index.member2group.at("user:carol")));
    print("  GROUP2GROUP(group:eng)   = {}", list(index.group2group.at("group:eng")));
    print("  intersection non-empty  -> carol ∈ group:eng: {}   (1 lookup at any nesting depth)",
          index.is_member("user:carol", "group:eng"));
    wait();

    title("5. The new-enemy problem: an ACL change, then new content");
    const int v2 = store.write({}, {"group:eng#member@group:sre#member"});
    print("  v{}: admin removes group:sre from group:eng (carol loses access).", v2);
    print(
        "  Then dave writes the Q3 incident review into doc:readme; the app stores the\n"
        "  content WITH zookie = v{} (from its content-change check).\n",
        v2);
    Zanzibar replica(DOCS_CONFIG, store);
    print("  A lagging replica evaluates carol's read at its snapshot v{}:", v1);
    show_check(replica, "doc:readme", "viewer", "user:carol", v1);
    print("  ^ carol would see content written AFTER she lost access.\n");
    print("  With the zookie, the check must use a snapshot >= v{}:", v2);
    show_check(replica, "doc:readme", "viewer", "user:carol", v2);
    print(
        "\n  The zookie is an opaque, client-stored token: 'evaluate at least this fresh'. Most\n"
        "  checks can still be served from slightly stale, well-cached snapshots.");
}
