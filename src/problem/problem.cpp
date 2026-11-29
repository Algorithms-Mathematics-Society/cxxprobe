#include "cxxprobe/problem.hpp"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>
#include <stdexcept>

#include "cxxprobe/project.hpp"
#include "cxxprobe/project_discovery.hpp"

namespace cxxprobe::problem {

namespace {

// Accepts "2s", "500ms", "2000" (raw = ms). Mirrors the CLI's duration
// parser (cli/common/text_utils.cpp) — kept as a small private duplicate
// here rather than a shared dependency, since the two live in different
// subsystems (library vs. CLI) and the parser is a handful of lines.
std::chrono::milliseconds parse_duration_ms(const std::string& raw) {
    std::string_view sv{raw};
    std::string_view num;
    bool as_seconds = false;

    if (sv.size() >= 3 && sv.ends_with("ms")) {
        num = sv.substr(0, sv.size() - 2);
    } else if (sv.size() >= 2 && sv.back() == 's') {
        num = sv.substr(0, sv.size() - 1);
        as_seconds = true;
    } else {
        num = sv;
    }

    auto all_digits = [](std::string_view s) {
        return !s.empty() &&
               std::ranges::all_of(s, [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    if (!all_digits(num)) {
        throw std::runtime_error{
            std::format("invalid duration '{}' — use e.g. 2s, 500ms, 2000", raw)};
    }

    unsigned long val = std::stoul(std::string{num});
    if (as_seconds) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds{val});
    }
    return std::chrono::milliseconds{val};
}

std::vector<SymbolicCheck> parse_symbolic_list(const YAML::Node& node) {
    std::vector<SymbolicCheck> out;
    if (!node || !node.IsSequence()) {
        return out;
    }
    for (const auto& entry : node) {
        SymbolicCheck check;
        if (entry.IsScalar()) {
            check.pattern = entry.as<std::string>();
        } else if (entry.IsMap()) {
            if (!entry["pattern"]) {
                throw std::runtime_error{"symbolic check entry missing 'pattern'"};
            }
            check.pattern = entry["pattern"].as<std::string>();
            check.regex = entry["regex"] ? entry["regex"].as<bool>() : false;
            check.message = entry["message"] ? entry["message"].as<std::string>() : "";
        } else {
            throw std::runtime_error{"symbolic check entry must be a string or a map"};
        }
        out.push_back(std::move(check));
    }
    return out;
}

bool dir_has_case_files(const std::filesystem::path& dir) {
    if (!std::filesystem::is_directory(dir)) {
        return false;
    }
    std::filesystem::directory_iterator entries{dir};
    return std::ranges::any_of(entries,
                               [](const auto& entry) { return entry.path().extension() == ".in"; });
}

std::vector<std::string> cpp_files_in(const std::filesystem::path& dir) {
    std::vector<std::string> files;
    if (!std::filesystem::is_directory(dir)) {
        return files;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() == ".cpp") {
            files.push_back(entry.path().filename().string());
        }
    }
    std::ranges::sort(files);
    return files;
}

StatementConfig parse_statement_section(const YAML::Node& doc) {
    StatementConfig statement;
    YAML::Node s = doc["statement"];
    if (s) {
        if (s["dir"]) {
            statement.dir = s["dir"].as<std::string>();
        }
        if (s["entry"]) {
            statement.entry = s["entry"].as<std::string>();
        }
    }
    return statement;
}

CompilerConfig parse_compiler_section(const YAML::Node& doc) {
    CompilerConfig compiler;
    YAML::Node c = doc["compiler"];
    if (!c) {
        return compiler;
    }
    if (c["cxx"] && !c["cxx"].IsNull()) {
        compiler.cxx = c["cxx"].as<std::string>();
    }
    if (c["std"] && !c["std"].IsNull()) {
        compiler.std_flag = c["std"].as<std::string>();
    }
    if (c["flags"] && !c["flags"].IsNull()) {
        std::vector<std::string> flags;
        for (const auto& f : c["flags"]) {
            flags.push_back(f.as<std::string>());
        }
        compiler.flags = std::move(flags);
    }
    if (c["extra_sources"]) {
        for (const auto& s : c["extra_sources"]) {
            compiler.extra_sources.push_back(s.as<std::string>());
        }
    }
    return compiler;
}

LimitsOverride parse_limits_section(const YAML::Node& doc) {
    LimitsOverride limits;
    YAML::Node l = doc["limits"];
    if (!l) {
        return limits;
    }
    if (l["memory_mb"] && !l["memory_mb"].IsNull()) {
        limits.memory_mb = l["memory_mb"].as<std::size_t>();
    }
    if (l["cpu"] && !l["cpu"].IsNull()) {
        limits.cpu = l["cpu"].as<std::string>();
    }
    if (l["wall"] && !l["wall"].IsNull()) {
        limits.wall = l["wall"].as<std::string>();
    }
    if (l["pids"] && !l["pids"].IsNull()) {
        limits.pids = l["pids"].as<unsigned>();
    }
    return limits;
}

// Throws if tests.dir and tests.manifest are both explicitly set, or if
// tests.enabled is explicitly true but no case data is actually present.
// Labels of the cases a contestant may see. Absent means "all of them",
// which is what every problem written before this existed relies on.
std::vector<std::string> parse_sample_labels(const YAML::Node& tests) {
    std::vector<std::string> labels;
    if (!tests["samples"] || tests["samples"].IsNull()) {
        return labels;
    }
    if (!tests["samples"].IsSequence()) {
        throw std::runtime_error{"problem.yaml: tests.samples must be a list of case labels"};
    }
    for (const auto& label : tests["samples"]) {
        labels.push_back(label.as<std::string>());
    }
    return labels;
}

ManualTestsConfig parse_tests_section(const YAML::Node& doc,
                                      const std::filesystem::path& problem_dir) {
    ManualTestsConfig tests;
    std::optional<bool> enabled_explicit;
    YAML::Node t = doc["tests"];
    if (t) {
        if (t["enabled"]) {
            enabled_explicit = t["enabled"].as<bool>();
        }
        if (t["dir"]) {
            tests.dir = t["dir"].as<std::string>();
        }
        if (t["manifest"] && !t["manifest"].IsNull()) {
            tests.manifest = t["manifest"].as<std::string>();
        }
        if (t["dir"] && t["manifest"] && !t["manifest"].IsNull()) {
            throw std::runtime_error{
                "problem.yaml: tests.dir and tests.manifest are mutually exclusive"};
        }
        tests.samples = parse_sample_labels(t);
    }

    bool resource_present = tests.manifest ? std::filesystem::exists(problem_dir / *tests.manifest)
                                           : dir_has_case_files(problem_dir / tests.dir);
    if (enabled_explicit) {
        if (*enabled_explicit && !resource_present) {
            throw std::runtime_error{std::format(
                "problem.yaml: tests.enabled is true but no test cases found under '{}'",
                (tests.manifest ? *tests.manifest : tests.dir))};
        }
        tests.enabled = *enabled_explicit;
    } else {
        tests.enabled = resource_present;
    }
    return tests;
}

// Throws if symbolic.enabled is explicitly true but neither must_include nor
// must_not_include has any entries.
SymbolicConfig parse_symbolic_section(const YAML::Node& doc) {
    SymbolicConfig symbolic;
    std::optional<bool> enabled_explicit;
    YAML::Node s = doc["symbolic"];
    if (s) {
        if (s["enabled"]) {
            enabled_explicit = s["enabled"].as<bool>();
        }
        symbolic.must_include = parse_symbolic_list(s["must_include"]);
        symbolic.must_not_include = parse_symbolic_list(s["must_not_include"]);
    }

    bool has_checks = !symbolic.must_include.empty() || !symbolic.must_not_include.empty();
    if (enabled_explicit) {
        if (*enabled_explicit && !has_checks) {
            throw std::runtime_error{
                "problem.yaml: symbolic.enabled is true but must_include/must_not_include are both "
                "empty"};
        }
        symbolic.enabled = *enabled_explicit;
    } else {
        symbolic.enabled = has_checks;
    }
    return symbolic;
}

// Throws if enabled is explicitly true but checker.dir/entry doesn't exist.
IoCheckerConfig parse_checker_io_section(const YAML::Node& c, const std::string& checker_dir,
                                         const std::filesystem::path& problem_dir) {
    IoCheckerConfig io_cfg;
    std::optional<bool> enabled_explicit;
    if (c && c["io"]) {
        YAML::Node io = c["io"];
        if (io["enabled"] && !io["enabled"].IsNull()) {
            enabled_explicit = io["enabled"].as<bool>();
        }
        if (io["entry"]) {
            io_cfg.entry = io["entry"].as<std::string>();
        }
        if (io["extra_flags"]) {
            for (const auto& f : io["extra_flags"]) {
                io_cfg.extra_flags.push_back(f.as<std::string>());
            }
        }
    }
    bool present = std::filesystem::exists(problem_dir / checker_dir / io_cfg.entry);
    if (enabled_explicit) {
        if (*enabled_explicit && !present) {
            throw std::runtime_error{
                std::format("problem.yaml: checker.io.enabled is true but '{}/{}' does not exist",
                            checker_dir, io_cfg.entry)};
        }
        io_cfg.enabled = *enabled_explicit;
    } else {
        io_cfg.enabled = present;
    }
    return io_cfg;
}

// Throws if enabled is explicitly true but checker.dir/entry doesn't exist.
BehaviorConfig parse_checker_behavior_section(const YAML::Node& c, const std::string& checker_dir,
                                              const std::filesystem::path& problem_dir) {
    BehaviorConfig behavior;
    std::optional<bool> enabled_explicit;
    if (c && c["behavior"]) {
        YAML::Node b = c["behavior"];
        if (b["enabled"] && !b["enabled"].IsNull()) {
            enabled_explicit = b["enabled"].as<bool>();
        }
        if (b["entry"]) {
            behavior.entry = b["entry"].as<std::string>();
        }
        if (b["extra_flags"]) {
            for (const auto& f : b["extra_flags"]) {
                behavior.extra_flags.push_back(f.as<std::string>());
            }
        }
    }
    bool present = std::filesystem::exists(problem_dir / checker_dir / behavior.entry);
    if (enabled_explicit) {
        if (*enabled_explicit && !present) {
            throw std::runtime_error{std::format(
                "problem.yaml: checker.behavior.enabled is true but '{}/{}' does not exist",
                checker_dir, behavior.entry)};
        }
        behavior.enabled = *enabled_explicit;
    } else {
        behavior.enabled = present;
    }
    return behavior;
}

CheckerConfig parse_checker_section(const YAML::Node& doc,
                                    const std::filesystem::path& problem_dir) {
    CheckerConfig checker;
    YAML::Node c = doc["checker"];
    if (c && c["dir"]) {
        checker.dir = c["dir"].as<std::string>();
    }
    checker.io = parse_checker_io_section(c, checker.dir, problem_dir);
    checker.behavior = parse_checker_behavior_section(c, checker.dir, problem_dir);
    return checker;
}

// Throws if validator.enabled is explicitly true but validator.dir/entry
// doesn't exist.
ValidatorConfig parse_validator_section(const YAML::Node& doc,
                                        const std::filesystem::path& problem_dir) {
    ValidatorConfig validator;
    std::optional<bool> enabled_explicit;
    YAML::Node v = doc["validator"];
    if (v) {
        if (v["enabled"] && !v["enabled"].IsNull()) {
            enabled_explicit = v["enabled"].as<bool>();
        }
        if (v["dir"]) {
            validator.dir = v["dir"].as<std::string>();
        }
        if (v["entry"]) {
            validator.entry = v["entry"].as<std::string>();
        }
        if (v["extra_flags"]) {
            for (const auto& f : v["extra_flags"]) {
                validator.extra_flags.push_back(f.as<std::string>());
            }
        }
    }
    bool present = std::filesystem::exists(problem_dir / validator.dir / validator.entry);
    if (enabled_explicit) {
        if (*enabled_explicit && !present) {
            throw std::runtime_error{
                std::format("problem.yaml: validator.enabled is true but '{}/{}' does not exist",
                            validator.dir, validator.entry)};
        }
        validator.enabled = *enabled_explicit;
    } else {
        validator.enabled = present;
    }
    return validator;
}

GeneratorsConfig parse_generators_section(const YAML::Node& doc) {
    GeneratorsConfig generators;
    YAML::Node g = doc["generators"];
    if (g) {
        if (g["dir"]) {
            generators.dir = g["dir"].as<std::string>();
        }
        if (g["plan"]) {
            generators.plan = g["plan"].as<std::string>();
        }
    }
    return generators;
}

// A solution entry's expected_verdict, as a cases::Verdict.
cxxprobe::cases::Verdict parse_expected_verdict(const YAML::Node& node, const std::string& file) {
    auto raw = node.as<std::string>();
    auto v = cxxprobe::cases::verdict_from_str(raw);
    if (!v) {
        throw std::runtime_error{
            std::format("problem.yaml: unknown expected_verdict '{}' on solution '{}'", raw, file)};
    }
    return *v;
}

// PASS or FAIL for one check type, case-insensitively.
ExpectedCheck parse_expected_check(const YAML::Node& node, std::string_view key,
                                   const std::string& file) {
    auto raw = node.as<std::string>();
    std::string upper;
    upper.reserve(raw.size());
    for (char c : raw) {
        upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    if (upper == "FAIL") {
        return ExpectedCheck::Fail;
    }
    if (upper == "PASS") {
        return ExpectedCheck::Pass;
    }
    throw std::runtime_error{
        std::format("problem.yaml: solutions.entries[].expected.{} on '{}' must be PASS or FAIL, "
                    "not '{}'",
                    key, file, raw)};
}

// The per-check form:
//
//   - { file: re_double_free.cpp, expected: { behavior: FAIL } }
//   - { file: gate_uses_vector.cpp, expected: { symbolic: FAIL } }
//   - { file: wa_off_by_one.cpp,  expected: { io: WA, behavior: FAIL } }
//
// Unknown keys throw rather than being ignored: a typo like `behaviour:` would
// otherwise silently declare nothing, which is the failure this form exists to
// prevent.
void parse_expected_map(const YAML::Node& node, SolutionEntry& entry) {
    if (!node.IsMap()) {
        throw std::runtime_error{std::format(
            "problem.yaml: solutions.entries[].expected on '{}' must be a map", entry.file)};
    }
    for (const auto& kv : node) {
        auto key = kv.first.as<std::string>();
        if (key == "io") {
            if (entry.verdict_declared) {
                throw std::runtime_error{
                    std::format("problem.yaml: solution '{}' sets both expected_verdict and "
                                "expected.io -- use one",
                                entry.file)};
            }
            entry.expected_verdict = parse_expected_verdict(kv.second, entry.file);
            entry.verdict_declared = true;
        } else if (key == "behavior") {
            entry.expected_behavior = parse_expected_check(kv.second, "behavior", entry.file);
        } else if (key == "symbolic") {
            entry.expected_symbolic = parse_expected_check(kv.second, "symbolic", entry.file);
        } else {
            throw std::runtime_error{
                std::format("problem.yaml: unknown key 'expected.{}' on solution '{}' -- expected "
                            "io, behavior or symbolic",
                            key, entry.file)};
        }
    }
}

// Throws on a missing 'file', an unknown expected_verdict string, or >1
// entry with no single entry marked primary: true.
std::vector<SolutionEntry> parse_declared_solution_entries(const YAML::Node& entries_node) {
    std::vector<SolutionEntry> entries;
    for (const auto& e : entries_node) {
        if (!e["file"]) {
            throw std::runtime_error{"problem.yaml: solutions.entries[] entry missing 'file'"};
        }
        SolutionEntry entry;
        entry.file = e["file"].as<std::string>();
        if (e["expected_verdict"]) {
            entry.expected_verdict = parse_expected_verdict(e["expected_verdict"], entry.file);
            entry.verdict_declared = true;
        }
        if (e["expected"]) {
            parse_expected_map(e["expected"], entry);
        }
        entry.primary = e["primary"] && e["primary"].as<bool>();
        entries.push_back(std::move(entry));
    }

    if (entries.size() == 1) {
        entries[0].primary = true;
    } else {
        auto primary_count =
            std::ranges::count_if(entries, [](const SolutionEntry& e) { return e.primary; });
        if (primary_count != 1) {
            throw std::runtime_error{
                "problem.yaml: solutions.entries has multiple entries — exactly one must set "
                "primary: true"};
        }
    }
    return entries;
}

// Infers a single, primary entry from the sole *.cpp file under dir. Throws
// if >1 *.cpp file exists (ambiguous primary solution); returns empty if
// none exist (deferred to whatever actually tries to compile a solution).
std::vector<SolutionEntry> infer_solution_entries(const std::filesystem::path& dir,
                                                  const std::string& dir_label) {
    std::vector<std::string> cpp_files = cpp_files_in(dir);
    if (cpp_files.size() > 1) {
        throw std::runtime_error{std::format(
            "problem.yaml: multiple .cpp files under '{}' and no solutions.entries declared — "
            "ambiguous primary solution",
            dir_label)};
    }
    if (cpp_files.empty()) {
        return {};
    }
    return {
        SolutionEntry{
            .file = cpp_files.front(),
            .expected_verdict = cxxprobe::cases::Verdict::AC,
            .primary = true,
        },
    };
}

SolutionsConfig parse_solutions_section(const YAML::Node& doc,
                                        const std::filesystem::path& problem_dir) {
    SolutionsConfig solutions;
    YAML::Node s = doc["solutions"];
    if (s && s["dir"]) {
        solutions.dir = s["dir"].as<std::string>();
    }

    bool has_declared_entries =
        s && s["entries"] && s["entries"].IsSequence() && s["entries"].size() > 0;
    solutions.entries = has_declared_entries
                            ? parse_declared_solution_entries(s["entries"])
                            : infer_solution_entries(problem_dir / solutions.dir, solutions.dir);
    return solutions;
}

AttachmentsConfig parse_attachments_section(const YAML::Node& doc) {
    AttachmentsConfig attachments;
    YAML::Node a = doc["attachments"];
    attachments.declared = a && !a.IsNull();
    if (a && a["dir"]) {
        attachments.dir = a["dir"].as<std::string>();
    }
    return attachments;
}

}  // namespace

std::string slugify(std::string_view title) {
    std::string out;
    out.reserve(title.size());
    bool last_was_dash = false;
    for (unsigned char ch : title) {
        if (std::isalnum(ch) != 0) {
            out += static_cast<char>(std::tolower(ch));
            last_was_dash = false;
        } else if (!last_was_dash && !out.empty()) {
            out += '-';
            last_was_dash = true;
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    return out;
}

namespace {

// A project part compiles against its project's shared sources and headers.
// Prepended so a part's own extra_sources may use shared symbols; naming a
// shared source again would only surface later as a duplicate-symbol link error.
void inject_project_shared(ProblemConfig& cfg) {
    const auto project_dir = cxxprobe::project::owning_project(cfg.problem_dir);
    if (!project_dir) {
        return;
    }
    const auto shared = cxxprobe::project::shared_inputs(*project_dir);
    std::vector<std::string> injected;
    injected.reserve(shared.sources.size());
    for (const auto& source : shared.sources) {
        for (const auto& own : cfg.compiler.extra_sources) {
            if (std::filesystem::weakly_canonical(cfg.problem_dir / own) == source) {
                throw std::runtime_error{std::format(
                    "compiler.extra_sources: '{}' is already a shared source of project '{}'", own,
                    project_dir->filename().string())};
            }
        }
        injected.push_back(std::filesystem::relative(source, cfg.problem_dir).generic_string());
    }
    cfg.compiler.extra_sources.insert(cfg.compiler.extra_sources.begin(), injected.begin(),
                                      injected.end());
    cfg.compiler.shared_sources = std::move(injected);
    if (shared.dir_exists) {
        cfg.compiler.include_dirs.push_back(
            std::filesystem::relative(shared.dir, cfg.problem_dir).generic_string());
    }
}

}  // namespace

ProblemConfig load(const std::filesystem::path& problem_yaml_path) {
    if (!std::filesystem::exists(problem_yaml_path)) {
        throw std::runtime_error{
            std::format("problem config not found: {}", problem_yaml_path.string())};
    }

    YAML::Node doc = YAML::LoadFile(problem_yaml_path.string());
    if (!doc.IsMap()) {
        throw std::runtime_error{"problem.yaml must be a mapping"};
    }

    int version = doc["version"] ? doc["version"].as<int>() : 0;
    if (version != 2) {
        throw std::runtime_error{
            std::format("unsupported problem.yaml version {} (expected 2)", version)};
    }
    if (!doc["name"]) {
        throw std::runtime_error{"problem.yaml missing required 'name'"};
    }

    ProblemConfig cfg;
    cfg.problem_dir = std::filesystem::absolute(problem_yaml_path.parent_path());
    cfg.slug = cxxprobe::project::problem_slug(cfg.problem_dir);
    cfg.name = doc["name"].as<std::string>();

    cfg.statement = parse_statement_section(doc);
    cfg.compiler = parse_compiler_section(doc);
    cfg.limits = parse_limits_section(doc);
    cfg.tests = parse_tests_section(doc, cfg.problem_dir);
    cfg.checker = parse_checker_section(doc, cfg.problem_dir);
    cfg.validator = parse_validator_section(doc, cfg.problem_dir);
    cfg.generators = parse_generators_section(doc);
    cfg.solutions = parse_solutions_section(doc, cfg.problem_dir);
    cfg.symbolic = parse_symbolic_section(doc);
    cfg.attachments = parse_attachments_section(doc);
    inject_project_shared(cfg);

    return cfg;
}

ProblemConfig load_from_dir(const std::filesystem::path& problem_dir) {
    return load(problem_dir / "problem.yaml");
}

const SolutionEntry& primary_solution(const SolutionsConfig& solutions) {
    if (solutions.entries.empty()) {
        throw std::runtime_error{"no solutions declared"};
    }
    auto it =
        std::ranges::find_if(solutions.entries, [](const SolutionEntry& e) { return e.primary; });
    if (it == solutions.entries.end()) {
        throw std::runtime_error{"no solutions entry marked primary"};
    }
    return *it;
}

ResolvedCompiler resolve_compiler(const CompilerConfig& override_cfg,
                                  const ProjectDefaults& defaults) {
    return ResolvedCompiler{
        .cxx = override_cfg.cxx.value_or(defaults.cxx),
        .std_flag = override_cfg.std_flag.value_or(defaults.std_flag),
        .flags = override_cfg.flags.value_or(defaults.flags),
        .extra_sources = override_cfg.extra_sources,
        .shared_sources = override_cfg.shared_sources,
        .include_dirs = override_cfg.include_dirs,
    };
}

cxxprobe::sandbox::Limits resolve_limits(const LimitsOverride& override_cfg,
                                         const ProjectDefaults& defaults) {
    cxxprobe::sandbox::Limits limits = defaults.limits;
    if (override_cfg.memory_mb) {
        limits.memory_bytes = *override_cfg.memory_mb * 1024UL * 1024UL;
    }
    if (override_cfg.cpu) {
        limits.cpu = parse_duration_ms(*override_cfg.cpu);
    }
    if (override_cfg.wall) {
        limits.wall = parse_duration_ms(*override_cfg.wall);
    }
    if (override_cfg.pids) {
        limits.max_pids = *override_cfg.pids;
    }
    return limits;
}

std::vector<std::filesystem::path> find_problem_dirs(const std::filesystem::path& contest_dir) {
    std::vector<std::filesystem::path> dirs;
    for (const auto& entry : cxxprobe::project::discover_problems(contest_dir)) {
        dirs.push_back(entry.dir);
    }
    return dirs;
}

}  // namespace cxxprobe::problem
