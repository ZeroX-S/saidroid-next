// The framework sends only the calling app's visible records. Never use argv
// or environment variables to select another caller's registry or scan APKs.
#include "../host/third_party/json.hpp"
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
using Json = nlohmann::json;
using std::string;

struct Options {
    string operation, filter;
    bool file = false, system = false, third_party = false;
    bool disabled_only = false, installer = false;
    bool show_uid = false, show_versioncode = false;
    long filter_uid = -1;
};

[[noreturn]] void usage(int argc = 0, char **argv = nullptr) {
    if (argc >= 2 && argv && argv[1]) {
        string cmd = argv[1];
        if (cmd == "path" || cmd == "dump") {
            throw std::runtime_error("Error: no package specified");
        }
        throw std::runtime_error("Error: unknown command '" + cmd + "'");
    }
    throw std::runtime_error("Error: no command specified");
}

void check_current_user_arg(const char *val) {
    string current = std::to_string(getuid() / 100000);
    if (!val || (current != val && string("current") != val)) {
        throw std::runtime_error("only the current Android user is available");
    }
}

Options parse(int argc, char **argv) {
    if (argc < 2) usage(argc, argv);
    Options o;
    o.operation = argv[1];
    int i = 2;
    if (o.operation == "get-install-location" || o.operation == "get-max-users" ||
        o.operation == "get-max-running-users") {
        if (i != argc) usage(argc, argv);
        return o;
    }
    if (o.operation == "has-feature") {
        if (i >= argc || i + 2 < argc) usage(argc, argv);
        o.filter = argv[i++];
        if (i < argc) {
            char *end = nullptr;
            long ver = strtol(argv[i++], &end, 10);
            if (!end || *end != '\0') usage(argc, argv);
            o.filter_uid = ver;
        }
        return o;
    }
    if (o.operation == "dump") {
        bool user = false;
        while (i < argc) {
            string arg = argv[i++];
            if (arg == "--user" && !user && i < argc) {
                check_current_user_arg(argv[i++]);
                user = true;
            } else if (!arg.empty() && arg[0] != '-' && o.filter.empty()) {
                o.filter = arg;
            } else {
                usage(argc, argv);
            }
        }
        if (o.filter.empty()) usage(argc, argv);
        return o;
    }
    if (o.operation == "resolve-activity" || o.operation == "query-activities" ||
        o.operation == "query-services" || o.operation == "query-receivers") {
        while (i < argc) {
            string arg = argv[i++];
            if (arg == "--user") {
                if (i >= argc) usage(argc, argv);
                check_current_user_arg(argv[i++]);
            } else if (arg == "--brief" || arg == "--components") {
                continue;
            } else if (arg == "-a" || arg == "-c" || arg == "-d" || arg == "-t" ||
                       arg == "-e" || arg == "-n" || arg == "-p" || arg == "-f") {
                if (i >= argc) usage(argc, argv);
                ++i;
            }
        }
        return o;
    }
    if (o.operation == "list") {
        if (i == argc) usage(argc, argv);
        o.operation = argv[i++];
        if (o.operation == "features" || o.operation == "libraries" ||
            o.operation == "users" || o.operation == "permission-groups") {
            if (i != argc) usage(argc, argv);
            return o;
        }
        if (o.operation == "permissions") {
            bool have_group = false;
            while (i < argc) {
                string arg = argv[i++];
                if (!arg.empty() && arg[0] == '-' && arg.size() >= 2 && arg[1] != '-') {
                    for (size_t k = 1; k < arg.size(); ++k) {
                        char ch = arg[k];
                        if (ch != 'g' && ch != 'f' && ch != 's' && ch != 'd' && ch != 'u')
                            usage(argc, argv);
                    }
                } else if (!have_group && (arg.empty() || arg[0] != '-')) {
                    o.filter = arg;
                    have_group = true;
                } else {
                    usage(argc, argv);
                }
            }
            return o;
        }
        if (o.operation == "instrumentation") {
            bool have_target = false;
            while (i < argc) {
                string flag = argv[i++];
                if (flag == "-f") {
                    o.file = true;
                } else if (!have_target && !flag.empty() && flag[0] != '-') {
                    o.filter = flag;
                    have_target = true;
                } else {
                    usage(argc, argv);
                }
            }
            return o;
        }
        if (o.operation == "package") o.operation = "packages";
        if (o.operation != "packages") usage(argc, argv);
    } else if (o.operation != "path") {
        usage(argc, argv);
    }

    bool user = false, have_filter = false, have_uid = false;
    while (i < argc) {
        string arg = argv[i++];
        if (!arg.empty() && arg[0] == '-') {
            if (arg == "--user" && !user && i < argc) {
                check_current_user_arg(argv[i++]);
                user = true;
            } else if (o.operation == "packages" && arg == "--show-versioncode") {
                o.show_versioncode = true;
            } else if (o.operation == "packages" && arg == "--uid" && !have_uid && i < argc) {
                char *end = nullptr;
                long u = strtol(argv[i++], &end, 10);
                if (!end || *end != '\0' || u < 0) usage(argc, argv);
                o.filter_uid = u;
                have_uid = true;
            } else if (o.operation != "packages" || arg.size() < 2 || arg[1] == '-') {
                usage(argc, argv);
            } else {
                for (size_t k = 1; k < arg.size(); ++k) {
                    switch (arg[k]) {
                    case 'f': o.file = true; break;
                    case '3': o.third_party = true; break;
                    case 's': o.system = true; break;
                    case 'a': break;
                    case 'e': break;
                    case 'd': o.disabled_only = true; break;
                    case 'u': break;
                    case 'i': o.installer = true; break;
                    case 'l': break;
                    case 'U': o.show_uid = true; break;
                    default: usage(argc, argv);
                    }
                }
            }
        } else if (!have_filter) {
            o.filter = arg;
            have_filter = true;
        } else {
            usage(argc, argv);
        }
    }
    if (o.operation == "path" && o.filter.empty()) usage(argc, argv);
    return o;
}

string field(const Json &value) {
    const auto &s = value.get_ref<const string &>();
    if (s.empty() || s.find_first_of("\r\n\0", 0, 3) != string::npos)
        throw std::runtime_error("invalid package metadata");
    return s;
}

Json read_view() {
    const char *caller = getenv("SAILDROID_PACKAGE");
    const char *count = getenv("SAILDROID_PM_PARTS");
    if (!caller || !*caller || !count || getuid() != geteuid())
        throw std::runtime_error("missing application identity");
    char *end;
    long parts = strtol(count, &end, 10);
    if (*end || parts < 1 || parts > 16) throw std::runtime_error("invalid package view");
    string data;
    for (int i = 0; i < parts; ++i) {
        const char *part = getenv(("SAILDROID_PM_VIEW_" + std::to_string(i)).c_str());
        if (!part) throw std::runtime_error("incomplete package view");
        data += part;
    }
    auto view = Json::parse(data);
    if (view.at("caller") != caller || view.at("uid") != getuid() ||
        !view.at("packages").is_object() || !view.at("packages").contains(caller))
        throw std::runtime_error("application identity mismatch");
    return view;
}

int parse_env_int(const char *name, int fallback, int lo, int hi) {
    const char *raw = getenv(name);
    if (!raw || !*raw) return fallback;
    char *end = nullptr;
    long v = strtol(raw, &end, 10);
    if (*end != '\0' || v < lo || v > hi) return fallback;
    return static_cast<int>(v);
}

int run_wm(int argc, char **argv) {
    if (argc != 2) throw std::runtime_error("Error: unknown window command");
    string sub = argv[1];
    if (sub != "size" && sub != "density")
        throw std::runtime_error("Error: unknown window command '" + sub + "'");
    int width = parse_env_int("SAILDROID_DISPLAY_WIDTH", 1080, 120, 16384);
    int height = parse_env_int("SAILDROID_DISPLAY_HEIGHT", 2160, 120, 16384);
    int density = parse_env_int("SAILDROID_DISPLAY_DENSITY", 420, 120, 640);
    if (getenv("SAILDROID_PM_PARTS")) {
        auto view = read_view();
        if (view.contains("display") && view.at("display").is_object()) {
            const auto &d = view.at("display");
            int vw = d.value("width", 0);
            int vh = d.value("height", 0);
            int vd = d.value("density", 0);
            if (vw >= 120 && vw <= 16384) width = vw;
            if (vh >= 120 && vh <= 16384) height = vh;
            if (vd >= 120 && vd <= 640) density = vd;
        }
    }
    if (sub == "size") {
        std::cout << "Physical size: " << width << 'x' << height << '\n';
    } else {
        std::cout << "Physical density: " << density << '\n';
    }
    return 0;
}

int run_am(int argc, char **argv) {
    if (argc != 2 || string(argv[1]) != "get-config")
        throw std::runtime_error("Error: unknown activity command");
    string cfg_line;
    string abi_line = "arm64-v8a";
    if (getenv("SAILDROID_PM_PARTS")) {
        auto view = read_view();
        if (view.contains("config") && view.at("config").is_object()) {
            const auto &c = view.at("config");
            if (c.contains("config") && c.at("config").is_string())
                cfg_line = field(c.at("config"));
            if (c.contains("abi") && c.at("abi").is_string())
                abi_line = field(c.at("abi"));
        }
    }
    if (cfg_line.empty()) {
        int width = parse_env_int("SAILDROID_DISPLAY_WIDTH", 1080, 120, 16384);
        int height = parse_env_int("SAILDROID_DISPLAY_HEIGHT", 2160, 120, 16384);
        int density = parse_env_int("SAILDROID_DISPLAY_DENSITY", 420, 120, 640);
        int wdp = (width * 160) / density;
        int hdp = (height * 160) / density;
        int swdp = wdp < hdp ? wdp : hdp;
        const char *orient = width > height ? "land" : "port";
        cfg_line = "zh-rCN-ldltr-sw" + std::to_string(swdp) + "dp-w" +
                   std::to_string(wdp) + "dp-h" + std::to_string(hdp) + "dp-" +
                   std::to_string(density) +
                   "dpi-normal-long-notround-lowdr-nowidecg-" + orient +
                   "-notnight-finger-keyshidden-nokeys-navhidden-nonav-v28";
    }
    std::cout << "config: " << cfg_line << "\nabi: " << abi_line << '\n';
    return 0;
}

int query(const Options &o, const Json &view) {
    if (o.operation == "get-install-location") {
        std::cout << "0[auto]\n";
        return 0;
    }
    if (o.operation == "get-max-users" || o.operation == "get-max-running-users") {
        std::cout << "Maximum supported users: 1\n";
        return 0;
    }
    if (o.operation == "users") {
        long user_id = static_cast<long>(getuid() / 100000);
        std::cout << "Users:\n\tUserInfo{" << user_id << ":Owner:13} running\n";
        return 0;
    }
    if (o.operation == "permission-groups") {
        static const char *const kGroups[] = {
            "android.permission-group.CALENDAR",
            "android.permission-group.CAMERA",
            "android.permission-group.CONTACTS",
            "android.permission-group.LOCATION",
            "android.permission-group.MICROPHONE",
            "android.permission-group.PHONE",
            "android.permission-group.SENSORS",
            "android.permission-group.SMS",
            "android.permission-group.STORAGE",
        };
        for (const char *g : kGroups) std::cout << "permission group:" << g << '\n';
        return 0;
    }
    if (o.operation == "permissions") {
        if (o.filter.empty()) std::cout << "All Permissions:\n";
        return 0;
    }
    if (o.operation == "instrumentation") return 0;
    if (o.operation == "resolve-activity") {
        std::cout << "No activity found\n";
        return 0;
    }
    if (o.operation == "query-activities") {
        std::cout << "No activities found\n";
        return 0;
    }
    if (o.operation == "query-services") {
        std::cout << "No services found\n";
        return 0;
    }
    if (o.operation == "query-receivers") {
        std::cout << "No receivers found\n";
        return 0;
    }
    if (o.operation == "has-feature") {
        bool found = false;
        for (const auto &item : view.at("features")) {
            if (field(item) == o.filter) {
                found = true;
                break;
            }
        }
        if (found && o.filter_uid > 0) found = false;
        std::cout << (found ? "true\n" : "false\n");
        return found ? 0 : 1;
    }
    if (o.operation == "features" || o.operation == "libraries") {
        std::set<string> names;
        for (const auto &item : view.at(o.operation)) names.insert(field(item));
        for (const auto &name : names)
            std::cout << (o.operation == "features" ? "feature:" : "library:") << name << '\n';
        return 0;
    }
    if (o.operation == "dump") {
        const auto &pkgs = view.at("packages");
        if (!pkgs.contains(o.filter)) {
            std::cout << "Unable to find package: " << o.filter << '\n';
            return 1;
        }
        const auto &app = pkgs.at(o.filter);
        const bool sys_pkg = app.at("system").get<bool>();
        long pkg_uid = sys_pkg ? 1000L : view.at("uid").get<long>();
        long user_id = static_cast<long>(getuid() / 100000);
        long vc = app.value("versionCode", sys_pkg ? 28L : 1L);
        long target_sdk = app.value("targetSdk", 28L);
        string apk_path = app.at("paths").empty() ? "" : field(app.at("paths").at(0));
        string code_dir = apk_path;
        if (code_dir.size() > 9 && code_dir.compare(code_dir.size() - 9, 9, "/base.apk") == 0) {
            code_dir.resize(code_dir.size() - 9);
        }
        std::cout << "Packages:\n  Package [" << o.filter << "]\n"
                  << "    userId=" << pkg_uid << "\n"
                  << "    codePath=" << code_dir << "\n"
                  << "    resourcePath=" << code_dir << "\n"
                  << "    primaryCpuAbi=arm64-v8a\n"
                  << "    versionCode=" << vc << " minSdk=21 targetSdk=" << target_sdk << "\n";
        if (app.contains("versionName") && app.at("versionName").is_string()) {
            std::cout << "    versionName=" << field(app.at("versionName")) << "\n";
        }
        std::cout << "    pkgFlags=[ " << (sys_pkg ? "SYSTEM " : "") << "HAS_CODE ALLOW_CLEAR_USER_DATA ]\n"
                  << "    User " << user_id << ": ceDataInode=0 installed=true hidden=false suspended=false stopped=false notLaunched=false enabled=0 instant=false virtual=false\n";
        return 0;
    }
    const long caller_uid = view.at("uid").get<long>();
    // JSON object keys are ordered. Never probe the filesystem for an
    // unknown name, even when the caller requests a full path.
    for (const auto &[name, app] : view.at("packages").items()) {
        if (o.operation == "path") {
            if (name != o.filter) continue;
            string output;
            for (const auto &apk : app.at("paths")) output += "package:" + field(apk) + "\n";
            if (output.empty()) return 1;
            std::cout << output;
            return 0;
        }
        const bool system = app.at("system").get<bool>();
        const long pkg_uid = system ? 1000L : caller_uid;
        if (o.filter_uid >= 0 && pkg_uid != o.filter_uid) continue;
        if (o.disabled_only || (o.third_party && system) || (o.system && !system) ||
            name.find(o.filter) == string::npos) continue;
        string prefix = o.file ? field(app.at("paths").at(0)) + "=" : "";
        string suffix;
        if (o.installer) suffix += "  installer=null";
        if (o.show_versioncode) {
            long vc = app.value("versionCode", system ? 28L : 1L);
            suffix += " versionCode:" + std::to_string(vc);
        }
        if (o.show_uid) {
            suffix += " uid:" + std::to_string(pkg_uid);
        }
        std::cout << "package:" << prefix << name << suffix << '\n';
    }
    return o.operation == "path" ? 1 : 0;
}

string prog_basename(const char *arg0) {
    if (!arg0) return "pm";
    const char *slash = strrchr(arg0, '/');
    return slash ? string(slash + 1) : string(arg0);
}
}  // namespace

int main(int argc, char **argv) {
    string tool = prog_basename(argc > 0 ? argv[0] : "pm");
    try {
        if (tool == "cmd") {
            if (argc < 2) throw std::runtime_error("Can't find service: ");
            string svc = argv[1];
            if (svc == "package") {
                tool = "pm";
                return query(parse(argc - 1, argv + 1), read_view());
            }
            if (svc == "window") {
                tool = "wm";
                return run_wm(argc - 1, argv + 1);
            }
            if (svc == "activity") {
                tool = "am";
                return run_am(argc - 1, argv + 1);
            }
            throw std::runtime_error("Can't find service: " + svc);
        }
        if (tool == "wm") return run_wm(argc, argv);
        if (tool == "am") return run_am(argc, argv);
        const auto options = parse(argc, argv);
        return query(options, read_view());
    } catch (const Json::exception &) {
        std::cerr << tool << ": invalid package view\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
    }
    return 1;
}
