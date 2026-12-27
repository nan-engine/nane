#include "storage_build.hpp"
#include "startup_trace.hpp"
#include "desktop_stdio.hpp"
#include "editor_application.hpp"

#include <exception>
#include <iostream>

int main(const int argc, char** argv) {
    nane::initialize_desktop_stdio();
    if (argc>1 && std::string_view(argv[1])=="--migrate-storage") {
        if ((argc!=4 && argc!=5) || (std::string_view(argv[3])=="--rollback")!=(argc==5)) return 2;
        std::string report;
        const bool ok=nane::manage_storage(argv[2],argv[3],argc==5 ? argv[4]:"",report);
        (ok ? std::cout : std::cerr) << report << '\n';
        return ok ? 0 : 1;
    }
    nane::trace_startup("entry");
    try {
        nane::EditorApplication application;
        return application.run(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "fatal exception: " << error.what() << '\n';
        return 1;
    }
}
