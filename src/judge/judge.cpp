#include "cxxprobe/judge.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <stdexcept>

#include "candidate_files.hpp"
#include "cxxprobe/cases.hpp"
#include "cxxprobe/compile.hpp"
#include "cxxprobe/sandbox.hpp"
#include "embedded_gtest/gtest_paths.hpp"
#include "judge_detail.hpp"

namespace cxxprobe::judge {

namespace fs = std::filesystem;

const char* status_str(Status s) {
    switch (s) {
        case Status::Pass:
            return "PASS";
        case Status::Fail:
            return "FAIL";
        case Status::Skipped:
            return "SKIPPED";
        case Status::Error:
            return "ERROR";
    }
    return "?";
}

namespace {

using detail::make_temp_path;
using detail::to_compile_report;

ManualTestsReport run_manual_tests(const cxxprobe::problem::ProblemConfig& config,
                                   const cxxprobe::sandbox::Limits& limits,
                                   const fs::path& binary_path, const std::string& checker_bin) {
    ManualTestsReport report;

    std::vector<cxxprobe::cases::TestCase> test_cases;
    try {
        test_cases =
            config.tests.manifest
                ? cxxprobe::cases::load_cases_manifest(config.problem_dir / *config.tests.manifest)
                : cxxprobe::cases::load_cases_dir(config.problem_dir / config.tests.dir);
    } catch (const std::exception&) {
        report.status = Status::Error;
        return report;
    }

    int judged_total = 0;
    for (auto& tc : test_cases) {
        CaseDetail detail;
        detail.label = tc.label;

        cxxprobe::sandbox::Result res;
        try {
            res = cxxprobe::sandbox::run({binary_path.string()}, tc.input_data, limits);
        } catch (const std::exception&) {
            report.cases.push_back(std::move(detail));
            if (tc.answer_data) {
                ++judged_total;
            }
            continue;
        }
        detail.exit_code = res.exit_code;
        detail.cpu_time_ms = res.cpu_time.count();
        detail.wall_time_ms = res.wall_time.count();
        detail.peak_memory_bytes = res.peak_memory_bytes;
        detail.stdout_text = res.stdout_data;
        detail.stderr_text = res.stderr_data;

        if (tc.answer_data) {
            ++judged_total;
            cxxprobe::cases::CheckerOutcome outcome =
                cxxprobe::cases::check_output(checker_bin, tc.input_data, res, *tc.answer_data);
            auto verdict = cxxprobe::cases::compute_verdict(res, limits, outcome.ac);
            detail.verdict = cxxprobe::cases::verdict_str(verdict);
            detail.checker_diagnostics = outcome.diagnostics;
            if (verdict == cxxprobe::cases::Verdict::AC) {
                ++report.passed;
            }
        }
        report.cases.push_back(std::move(detail));
    }

    report.total = judged_total;
    report.status =
        (judged_total == 0 || report.passed == judged_total) ? Status::Pass : Status::Fail;
    return report;
}

BehaviorReport run_behavior_checker(const cxxprobe::problem::ProblemConfig& config,
                                    const cxxprobe::problem::ProjectDefaults& defaults,
                                    const fs::path& submission_path,
                                    const cxxprobe::problem::ResolvedCompiler& resolved,
                                    CompileStepReport& compile_report_out) {
    BehaviorReport report;

    fs::path checker_src = config.problem_dir / config.checker.dir / config.checker.behavior.entry;
    if (!fs::exists(checker_src)) {
        report.status = Status::Error;
        return report;
    }

    fs::path binary_out = make_temp_path("cxxprobe-behavior");

    cxxprobe::embedded_gtest::ResolvedPaths gtest_paths = cxxprobe::embedded_gtest::resolve();

    std::vector<std::string> extra_flags;
    const auto candidate = detail::candidate_files(submission_path);
    detail::prepend_candidate_includes(extra_flags, candidate, submission_path,
                                       config.problem_dir / config.attachments.dir);
    extra_flags.push_back("-I" + gtest_paths.include_dir.string());
    extra_flags.push_back("-L" + gtest_paths.lib_dir.string());
    for (const auto& f : config.checker.behavior.extra_flags) {
        extra_flags.push_back(f);
    }
    // behavior_gtest.cpp includes the submission via this macro rather than a
    // hardcoded "solution.cpp", so `--submission <other.cpp>` grades correctly
    // through the behavior checker too, not just the manual/symbolic checks.
    const auto candidate_entry = fs::canonical(submission_path);
    extra_flags.push_back(std::format("-DCXXPROBE_SOLUTION_FILE=\"{}\"", candidate_entry.string()));
    extra_flags.emplace_back("-lgtest_main");
    extra_flags.emplace_back("-lgtest");
    extra_flags.emplace_back("-lpthread");

    // Only checker_src is compiled as its own translation unit — by
    // convention it #includes the submission itself (see the scaffolded
    // behavior_gtest.cpp template), so passing submission_path as a second,
    // separate source here would compile it twice and produce duplicate
    // symbols (most visibly a duplicate `main`, since the submission has
    // its own `main()` for the manual-tests build).
    for (const auto& dir : resolved.include_dirs) {
        extra_flags.push_back("-I" + (config.problem_dir / dir).string());
    }

    cxxprobe::compile::Request req;
    req.sources = {checker_src};
    if (candidate.bundled) {
        for (const auto& unit : candidate.units) {
            if (unit != candidate_entry) {
                req.sources.push_back(unit);
            }
        }
    }
    for (const auto& extra : resolved.extra_sources) {
        req.sources.push_back(config.problem_dir / extra);
    }
    req.cxx = resolved.cxx;
    req.std_flag = resolved.std_flag;
    req.flags = resolved.flags;
    req.extra_flags = std::move(extra_flags);
    req.output_binary = binary_out;
    req.working_dir = config.problem_dir;
    req.additional_inputs = candidate.files;
    if (candidate.bundled) {
        req.candidate_root = candidate.root;
    }

    cxxprobe::compile::Result cres = cxxprobe::compile::compile(req);
    compile_report_out = to_compile_report(cres);
    if (!cres.ok) {
        report.status = Status::Error;
        return report;
    }

    fs::path results_json = make_temp_path("cxxprobe-behavior-results");
    results_json += ".json";
    cxxprobe::sandbox::Limits run_limits =
        cxxprobe::problem::resolve_limits(config.limits, defaults);

    cxxprobe::sandbox::Result rres;
    try {
        rres = cxxprobe::sandbox::run({binary_out.string(), std::string{"--gtest_output=json:"} +
                                                                cxxprobe::sandbox::kOutputPath},
                                      "", run_limits,
                                      {.output = results_json, .keep_failed_output = true});
    } catch (const std::exception&) {
        report.status = Status::Error;
        fs::remove(binary_out);
        return report;
    }
    (void)rres;

    try {
        cxxprobe::gtest_report::Report gr = cxxprobe::gtest_report::parse_file(results_json);
        report.total = gr.tests;
        report.passed = gr.tests - gr.failures - gr.errors;
        report.cases = std::move(gr.cases);
        report.status = cxxprobe::gtest_report::all_passed(gr) ? Status::Pass : Status::Fail;
    } catch (const std::exception&) {
        report.status = Status::Error;
    }

    fs::remove(binary_out);
    fs::remove(results_json);
    return report;
}

// Severity order for aggregating the 3 sections into one overall status:
// Error > Fail > Pass > Skipped. Pass must outrank Skipped — otherwise a
// problem with e.g. only the behavior checker enabled (manual/symbolic both
// Skipped) would incorrectly report an overall "Skipped" instead of
// reflecting that the one enabled section actually ran and passed.
Status worse(Status a, Status b) {
    auto rank = [](Status s) {
        switch (s) {
            case Status::Error:
                return 3;
            case Status::Fail:
                return 2;
            case Status::Pass:
                return 1;
            case Status::Skipped:
                return 0;
        }
        return 0;
    };
    return rank(b) > rank(a) ? b : a;
}

// Compiles a single source into a fresh temp binary using the problem's
// resolved compiler settings, plus any extra_sources it declares. A project
// part's shared sources belong to the part's contract, not to the setter's
// I/O checker, which has its own main(); with_shared=false leaves them out.
cxxprobe::compile::Result compile_source(const cxxprobe::problem::ProblemConfig& config,
                                         const cxxprobe::problem::ResolvedCompiler& resolved,
                                         const fs::path& source, const fs::path& output,
                                         const std::vector<std::string>& extra_flags = {},
                                         bool with_shared = true) {
    cxxprobe::compile::Request req;
    const auto candidate = detail::candidate_files(source);
    req.sources = candidate.units;
    for (const auto& extra : resolved.extra_sources) {
        if (!with_shared && std::ranges::contains(resolved.shared_sources, extra)) {
            continue;
        }
        req.sources.push_back(config.problem_dir / extra);
    }
    req.cxx = resolved.cxx;
    req.std_flag = resolved.std_flag;
    req.flags = resolved.flags;
    req.extra_flags = extra_flags;
    detail::prepend_candidate_includes(req.extra_flags, candidate, source,
                                       config.problem_dir / config.attachments.dir);
    for (const auto& dir : resolved.include_dirs) {
        req.extra_flags.push_back("-I" + (config.problem_dir / dir).string());
    }
    req.output_binary = output;
    req.working_dir = config.problem_dir;
    req.additional_inputs = candidate.files;
    if (candidate.bundled) {
        req.candidate_root = candidate.root;
    }
    if (!with_shared) {
        req.additional_inputs.push_back(source.parent_path());
    }
    return cxxprobe::compile::compile(req);
}

// Compiles checker/checker.cpp when checker.io is enabled. Returns an empty
// path (with ok=true) when the problem has no I/O checker, in which case
// judging falls back to cases::token_equal.
struct CheckerBuild {
    bool ok{true};
    fs::path binary;
    CompileStepReport report;
};

CheckerBuild build_io_checker(const cxxprobe::problem::ProblemConfig& config,
                              const cxxprobe::problem::ResolvedCompiler& resolved) {
    CheckerBuild build;
    if (!config.checker.io.enabled) {
        return build;
    }
    fs::path binary = make_temp_path("cxxprobe-checker");
    fs::path src = config.problem_dir / config.checker.dir / config.checker.io.entry;
    cxxprobe::compile::Result res =
        compile_source(config, resolved, src, binary, config.checker.io.extra_flags,
                       /*with_shared=*/false);
    build.report = to_compile_report(res);
    build.ok = res.ok;
    if (res.ok) {
        build.binary = binary;
    } else {
        fs::remove(binary);
    }
    return build;
}

// Compiles the submission and, if checker.io is enabled, the I/O checker,
// then judges the manual test set. Leaves report.manual at Status::Error
// (with the relevant compile report populated) without attempting to judge
// anything if either compile step fails.
void judge_manual_tests_section(const cxxprobe::problem::ProblemConfig& config,
                                const cxxprobe::problem::ResolvedCompiler& resolved,
                                const cxxprobe::sandbox::Limits& run_limits,
                                const fs::path& submission_path, JudgeReport& report) {
    fs::path solution_binary = make_temp_path("cxxprobe-solution");
    cxxprobe::compile::Result cres =
        compile_source(config, resolved, submission_path, solution_binary);
    report.solution_compile = to_compile_report(cres);
    if (!cres.ok) {
        report.manual.status = Status::Error;
        fs::remove(solution_binary);
        return;
    }

    CheckerBuild checker = build_io_checker(config, resolved);
    report.checker_compile = checker.report;
    if (!checker.ok) {
        report.manual.status = Status::Error;
        fs::remove(solution_binary);
        return;
    }

    report.manual = run_manual_tests(config, run_limits, solution_binary, checker.binary.string());

    if (!checker.binary.empty()) {
        fs::remove(checker.binary);
    }
    fs::remove(solution_binary);
}

// Judges one already-declared solution against the manual tests and fills in
// the verdict it actually earned.
const char* expected_check_str(cxxprobe::problem::ExpectedCheck e) {
    return e == cxxprobe::problem::ExpectedCheck::Fail ? "FAIL" : "PASS";
}

// Records one check type's outcome and grades it against what the setter
// declared, if anything. An undeclared check is reported but not graded.
void record_outcome(SolutionCheck& out, std::string kind,
                    std::optional<cxxprobe::problem::ExpectedCheck> expected, std::string actual) {
    SolutionCheckOutcome o;
    o.kind = std::move(kind);
    o.actual = std::move(actual);
    if (expected) {
        o.graded = true;
        o.expected = expected_check_str(*expected);
        o.matched = (o.expected == o.actual);
    }
    out.outcomes.push_back(std::move(o));
}

// Runs the manual tests for one declared solution and records the I/O outcome.
// The I/O expectation keeps its original meaning -- a verdict, not PASS/FAIL --
// and defaults to AC for references without any explicit check expectation.
void check_solution_io(const cxxprobe::problem::ProblemConfig& config,
                       const cxxprobe::problem::ResolvedCompiler& resolved,
                       const cxxprobe::sandbox::Limits& run_limits, const std::string& checker_bin,
                       const fs::path& source, const cxxprobe::problem::SolutionEntry& entry,
                       SolutionCheck& out) {
    fs::path binary = make_temp_path("cxxprobe-alt-solution");
    cxxprobe::compile::Result cres = compile_source(config, resolved, source, binary);
    if (!cres.ok) {
        out.diagnostics = cres.diagnostics;
        fs::remove(binary);
    } else {
        ManualTestsReport manual = run_manual_tests(config, run_limits, binary, checker_bin);
        fs::remove(binary);

        std::vector<cxxprobe::cases::Verdict> verdicts;
        for (const auto& c : manual.cases) {
            if (auto v = cxxprobe::cases::verdict_from_str(c.verdict)) {
                verdicts.push_back(*v);
            }
        }
        if (verdicts.empty()) {
            out.diagnostics = "no test case produced a verdict (are .ans files present?)";
        } else {
            out.actual_verdict =
                cxxprobe::cases::verdict_str(cxxprobe::cases::worst_verdict(verdicts));
        }
    }

    SolutionCheckOutcome io;
    io.kind = "io";
    io.actual = out.actual_verdict;
    if (entry.verdict_declared || (!entry.expected_behavior && !entry.expected_symbolic)) {
        io.graded = true;
        io.expected = cxxprobe::cases::verdict_str(entry.expected_verdict);
        io.matched = (io.expected == io.actual);
    }
    out.outcomes.push_back(std::move(io));
}

// Builds and runs the behaviour checker against one declared solution. The
// checker already takes the submission path, so a mutant grades through it the
// same way `--submission` does.
void check_solution_behavior(const cxxprobe::problem::ProblemConfig& config,
                             const cxxprobe::problem::ProjectDefaults& defaults,
                             const cxxprobe::problem::ResolvedCompiler& resolved,
                             const fs::path& source, const cxxprobe::problem::SolutionEntry& entry,
                             SolutionCheck& out) {
    CompileStepReport behavior_compile;
    Status status = Status::Error;
    try {
        status = run_behavior_checker(config, defaults, source, resolved, behavior_compile).status;
    } catch (const std::exception&) {
        status = Status::Error;
    }
    if (status == Status::Error && !behavior_compile.diagnostics.empty() &&
        out.diagnostics.empty()) {
        out.diagnostics = behavior_compile.diagnostics;
    }
    record_outcome(out, "behavior", entry.expected_behavior, status_str(status));
}

// Match every explicit expectation and the implicit I/O AC for references.
void grade_declared_expectations(SolutionCheck& out) {
    out.matched = true;
    for (const auto& o : out.outcomes) {
        if (o.graded && !o.matched) {
            out.matched = false;
            if (out.mismatch.empty()) {
                out.mismatch = std::format("expected {} {}, got {}", o.kind, o.expected,
                                           o.actual.empty() ? "nothing" : o.actual);
            }
        }
    }
}

// Grades one declared non-primary solution against every check the problem
// enables, not just the manual tests.
//
// A mutant is only interesting if some check catches it, and most interesting
// mutants are invisible to manual tests: a clone that is not covariant, a
// comparator that is not transitive, a solution reaching for the container a
// symbolic rule forbids. Grading those against expected_verdict alone reported
// a permanent MISMATCH that meant nothing, so the real check had to be run by
// hand and never ran in CI at all.
void check_one_solution(const cxxprobe::problem::ProblemConfig& config,
                        const cxxprobe::problem::ProjectDefaults& defaults,
                        const cxxprobe::problem::ResolvedCompiler& resolved,
                        const cxxprobe::sandbox::Limits& run_limits, const std::string& checker_bin,
                        const cxxprobe::problem::SolutionEntry& entry, SolutionCheck& out) {
    fs::path source = config.problem_dir / config.solutions.dir / entry.file;
    if (!fs::exists(source)) {
        out.diagnostics = std::format("solution source not found: {}", source.string());
        return;
    }

    // Symbolic reads the source text, so it runs whether or not this mutant
    // compiles -- and a gate mutant that fails to compile still has a
    // meaningful symbolic result.
    if (config.symbolic.enabled) {
        std::string actual;
        try {
            cxxprobe::symbolic::Report sym = cxxprobe::symbolic::run(config.symbolic, source);
            actual = sym.passed ? "PASS" : "FAIL";
        } catch (const std::exception&) {
            actual = "ERROR";
        }
        record_outcome(out, "symbolic", entry.expected_symbolic, std::move(actual));
    } else if (entry.expected_symbolic) {
        record_outcome(out, "symbolic", entry.expected_symbolic, "SKIPPED");
    }

    if (config.tests.enabled) {
        check_solution_io(config, resolved, run_limits, checker_bin, source, entry, out);
    } else if (entry.verdict_declared) {
        SolutionCheckOutcome io;
        io.kind = "io";
        io.graded = true;
        io.expected = cxxprobe::cases::verdict_str(entry.expected_verdict);
        io.actual = "SKIPPED";
        out.outcomes.push_back(std::move(io));
    }
    if (config.checker.behavior.enabled) {
        check_solution_behavior(config, defaults, resolved, source, entry, out);
    } else if (entry.expected_behavior) {
        record_outcome(out, "behavior", entry.expected_behavior, "SKIPPED");
    }
    grade_declared_expectations(out);
}

}  // namespace

CustomRunReport run_custom_cases(const cxxprobe::problem::ProblemConfig& config,
                                 const cxxprobe::problem::ProjectDefaults& defaults,
                                 const fs::path& submission_path,
                                 const std::vector<CustomCase>& cases) {
    CustomRunReport report;

    if (!fs::exists(submission_path)) {
        throw std::runtime_error{
            std::format("submission source not found: {}", submission_path.string())};
    }
    // Existence is not enough: a directory exists too. Handing one to the
    // compiler gets it as far as the linker, which reports `file format not
    // recognized` against a path that looks plausible -- and that reads as a
    // broken toolchain rather than a caller passing the wrong argument,
    // which is exactly how it was first missed.
    if (!fs::is_regular_file(submission_path)) {
        throw std::runtime_error{
            std::format("submission is not a file: {}", submission_path.string())};
    }

    cxxprobe::problem::ResolvedCompiler resolved =
        cxxprobe::problem::resolve_compiler(config.compiler, defaults);
    cxxprobe::sandbox::Limits run_limits =
        cxxprobe::problem::resolve_limits(config.limits, defaults);

    fs::path solution_binary = make_temp_path("cxxprobe-custom-solution");
    cxxprobe::compile::Result cres =
        compile_source(config, resolved, submission_path, solution_binary);
    report.solution_compile = to_compile_report(cres);
    if (!cres.ok) {
        // The diagnostics are the whole answer here, and they are already on
        // the compile report. Status::Error, no cases.
        report.status = Status::Error;
        fs::remove(solution_binary);
        return report;
    }

    // Only built when something is actually going to be judged. A candidate
    // who supplied no expected output does not need the problem's checker,
    // and a problem whose checker fails to build should still be able to show
    // them what their code prints.
    const bool any_judged =
        std::ranges::any_of(cases, [](const CustomCase& c) { return c.expected.has_value(); });
    CheckerBuild checker;
    if (any_judged) {
        checker = build_io_checker(config, resolved);
        report.checker_compile = checker.report;
        if (!checker.ok) {
            report.status = Status::Error;
            fs::remove(solution_binary);
            return report;
        }
    }

    int judged_total = 0;
    int judged_passed = 0;

    for (const CustomCase& tc : cases) {
        CustomCaseResult out;
        out.label = tc.label;

        cxxprobe::sandbox::Result res;
        try {
            res = cxxprobe::sandbox::run({solution_binary.string()}, tc.input, run_limits);
        } catch (const std::exception& ex) {
            // The sandbox could not start it at all. Say so in stderr rather
            // than dropping the case, or the candidate sees a blank row.
            out.stderr_text = ex.what();
            report.cases.push_back(std::move(out));
            if (tc.expected) {
                ++judged_total;
            }
            continue;
        }

        out.ran = true;
        out.exit_code = res.exit_code;
        out.cpu_time_ms = res.cpu_time.count();
        out.wall_time_ms = res.wall_time.count();
        out.peak_memory_bytes = res.peak_memory_bytes;
        out.stdout_text = res.stdout_data;
        out.stderr_text = res.stderr_data;

        if (tc.expected) {
            ++judged_total;
            cxxprobe::cases::CheckerOutcome outcome =
                cxxprobe::cases::check_output(checker.binary.string(), tc.input, res, *tc.expected);
            auto verdict = cxxprobe::cases::compute_verdict(res, run_limits, outcome.ac);
            out.verdict = cxxprobe::cases::verdict_str(verdict);
            out.checker_diagnostics = outcome.diagnostics;
            if (verdict == cxxprobe::cases::Verdict::AC) {
                ++judged_passed;
            }
        }
        report.cases.push_back(std::move(out));
    }

    if (!checker.binary.empty()) {
        fs::remove(checker.binary);
    }
    fs::remove(solution_binary);

    report.status =
        (judged_total == 0 || judged_passed == judged_total) ? Status::Pass : Status::Fail;
    return report;
}

JudgeReport run_problem(const cxxprobe::problem::ProblemConfig& config,
                        const cxxprobe::problem::ProjectDefaults& defaults,
                        const std::optional<fs::path>& submission_override) {
    JudgeReport report;
    report.problem_name = config.name;
    report.slug = config.slug;

    fs::path submission_path;
    if (submission_override) {
        submission_path = *submission_override;
    } else {
        const cxxprobe::problem::SolutionEntry& primary =
            cxxprobe::problem::primary_solution(config.solutions);
        submission_path = config.problem_dir / config.solutions.dir / primary.file;
    }
    if (!fs::exists(submission_path)) {
        throw std::runtime_error{
            std::format("submission source not found: {}", submission_path.string())};
    }
    report.submission_path = submission_path.string();

    // Symbolic checks only need the source text — run regardless of whether
    // the submission ends up compiling cleanly.
    if (config.symbolic.enabled) {
        try {
            cxxprobe::symbolic::Report sym = cxxprobe::symbolic::run(
                config.symbolic, detail::candidate_files(submission_path).files);
            report.symbolic.status = sym.passed ? Status::Pass : Status::Fail;
            report.symbolic.checks = std::move(sym.outcomes);
        } catch (const std::exception&) {
            report.symbolic.status = Status::Error;
        }
    }

    cxxprobe::problem::ResolvedCompiler resolved =
        cxxprobe::problem::resolve_compiler(config.compiler, defaults);
    cxxprobe::sandbox::Limits run_limits =
        cxxprobe::problem::resolve_limits(config.limits, defaults);

    if (config.tests.enabled) {
        judge_manual_tests_section(config, resolved, run_limits, submission_path, report);
    }

    if (config.checker.behavior.enabled) {
        report.behavior = run_behavior_checker(config, defaults, submission_path, resolved,
                                               report.behavior_compile);
    }

    report.overall =
        worse(worse(report.manual.status, report.symbolic.status), report.behavior.status);
    return report;
}

std::vector<SolutionCheck> verify_additional_solutions(
    const cxxprobe::problem::ProblemConfig& config,
    const cxxprobe::problem::ProjectDefaults& defaults) {
    std::vector<SolutionCheck> checks;
    if (config.solutions.entries.size() <= 1) {
        return checks;
    }
    cxxprobe::problem::ResolvedCompiler resolved =
        cxxprobe::problem::resolve_compiler(config.compiler, defaults);
    cxxprobe::sandbox::Limits run_limits =
        cxxprobe::problem::resolve_limits(config.limits, defaults);

    // Built once and shared across every declared solution — recompiling the
    // checker per solution would multiply the cost of a problem with several
    // reference solutions for no benefit. Only the manual tests use it, so a
    // problem without them does not pay for it.
    CheckerBuild checker;
    if (config.tests.enabled) {
        checker = build_io_checker(config, resolved);
    }

    for (const auto& entry : config.solutions.entries) {
        if (entry.primary) {
            continue;
        }
        SolutionCheck out;
        out.file = entry.file;
        out.expected_verdict = cxxprobe::cases::verdict_str(entry.expected_verdict);
        if (config.tests.enabled && !checker.ok) {
            out.diagnostics = "checker failed to compile:\n" + checker.report.diagnostics;
        } else {
            try {
                check_one_solution(config, defaults, resolved, run_limits, checker.binary.string(),
                                   entry, out);
            } catch (const std::exception& ex) {
                out.diagnostics = ex.what();
            }
        }
        checks.push_back(std::move(out));
    }

    if (!checker.binary.empty()) {
        fs::remove(checker.binary);
    }
    return checks;
}

}  // namespace cxxprobe::judge
