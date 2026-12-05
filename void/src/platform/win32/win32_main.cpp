#define NOMINMAX
#include <windows.h>
#include <winuser.h>

#include "application.h"
#include "logger/log.h"
#include "logger/log_stress.h"

namespace
{
// The logger wraps the whole engine lifetime (logger.md "Lifetime"): it starts before Vallocator,
// JobSystem and FS, and stops after `delete app`, so asserts in any of them reach the log file.
int run_engine()
{
    using namespace VoidEngine;

    const Logger::LoggerDesc log_desc{};
    Logger::startup(log_desc);

#ifdef VOID_DEBUG
    if (std::strstr(GetCommandLineA(), "--log-stress"))
    {
        const int result = Logger::run_stress_test(log_desc.file_path, 16, 20000);
        Logger::shutdown();
        return result;
    }
#endif

    Application *app = new Application();
    if (app->startup())
    {
        app->update();
    }
    app->shutdown();
    delete app;

    Logger::shutdown();
    return 0;
}
} // namespace

#ifdef VOID_DEBUG

int main()
{
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
    //_CrtSetBreakAlloc(178);
    return run_engine();
}

#else

#ifdef VOID_WIN32
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hInstPrev, PSTR cmdline, int cmdshow)
{
    return run_engine();
}
#else
#endif // VOID_WIN32

#endif // VOID_DEBUG
