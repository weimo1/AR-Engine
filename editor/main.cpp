#include "editor/AppPaths.h"
#include "editor/BenchmarkRun.h"
#include "editor/app/EditorApp.h"
#include <algorithm>
#include <cstdio>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

int wmain(int argc, wchar_t** argv) {
#ifdef _WIN32
    ::SetConsoleOutputCP(CP_UTF8);
#endif
    const auto exeDir = ar::app::currentExecutableDirectory();
    if (!exeDir) {
        std::fprintf(stderr, "%s\n", exeDir.error().c_str());
        return 1;
    }
    std::vector<std::wstring_view> args;
    if (argc > 1) {
        args.reserve(static_cast<std::size_t>(argc - 1));
        for (int index = 1; index < argc; ++index) {
            args.emplace_back(argv[index]);
        }
    }

    const auto explicitOutput = ar::app::extractExplicitOutputArg(args);
    std::filesystem::path baseOutput;
    if (explicitOutput) {
        baseOutput = *explicitOutput;
    } else {
        const auto defaultOutput = ar::app::defaultOutputDirectoryFor(*exeDir);
        if (!defaultOutput) {
            std::fprintf(stderr, "%s\n", defaultOutput.error().c_str());
            return 1;
        }
        baseOutput = *defaultOutput;
    }
    const auto paths = ar::app::resolveAppPaths(*exeDir, explicitOutput, baseOutput);
    if (!paths) {
        std::fprintf(stderr, "%s\n", paths.error().c_str());
        return 1;
    }

    const auto options = ar::app::parseLaunchOptions(args, *paths);
    if (!options) {
        const auto usage = ar::app::launchUsageText();
        std::fwrite(usage.data(), 1, usage.size(), stderr);
        return 2;
    }

    if (options->benchmarkSpec) {
        const auto benchConfig = ar::app::loadBenchmarkConfig(*options->benchmarkSpec, *paths);
        if (!benchConfig) {
            std::fprintf(stderr, "%s\n", benchConfig.error().c_str());
            return 2;
        }
        return ar::app::runBenchmark(*benchConfig, *paths);
    }

    const bool hasExplicitSceneArg =
        std::ranges::any_of(args, [](std::wstring_view arg) { return arg == L"--scene"; });
    return ar::app::EditorApp{}.run(*options, *paths, hasExplicitSceneArg);
}
