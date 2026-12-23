// The framework sends only the calling app's visible records. Never use argv
// or environment variables to select another caller's registry or scan APKs.
#include "../host/third_party/json.hpp"
#include <cstdlib>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {
using Json = nlohmann::json;
using std::string;

struct Options {
    string operation, filter;
    bool file = false, system = false, third_party = false;
};

[[noreturn]] void usage() {
    throw std::runtime_error("read-only command: path [--user ID] PACKAGE | list features | "
                             "list libraries | list packages [-f] [-3] [-s] [--user ID] [FILTER]");
}

Options parse(int argc, char **argv) {
    if (argc < 2) usage();
    Options o;
    o.operation = argv[1];
    int i = 2;
    if (o.operation == "list") {
        if (i == argc) usage();
        o.operation = argv[i++];
        if (o.operation == "features" || o.operation == "libraries") {
            if (i != argc) usage();
            return o;
        }
        if (o.operation != "packages") usage();
    } else if (o.operation != "path") usage();

    bool user = false;
    while (i < argc && argv[i][0] == '-') {
        string flag = argv[i++];
        if (flag == "--user" && !user && i < argc) {
            if (std::to_string(getuid() / 100000) != argv[i++])
                throw std::runtime_error("only the current Android user is available");
            user = true;
        } else if (o.operation != "packages") usage();
        else if (flag == "-f") o.file = true;
        else if (flag == "-3") o.third_party = true;
        else if (flag == "-s") o.system = true;
        else usage();
    }
    if (i < argc) o.filter = argv[i++];
    if (i != argc || (o.operation == "path" && o.filter.empty())) usage();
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

int query(const Options &o, const Json &view) {
    if (o.operation == "features" || o.operation == "libraries") {
        std::set<string> names;
        for (const auto &item : view.at(o.operation)) names.insert(field(item));
        for (const auto &name : names)
            std::cout << (o.operation == "features" ? "feature:" : "library:") << name << '\n';
        return 0;
    }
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
        if ((o.third_party && system) || (o.system && !system) ||
            name.find(o.filter) == string::npos) continue;
        string prefix = o.file ? field(app.at("paths").at(0)) + "=" : "";
        std::cout << "package:" << prefix << name << '\n';
    }
    return o.operation == "path" ? 1 : 0;
}
}  // namespace

int main(int argc, char **argv) {
    try {
        const auto options = parse(argc, argv);
        return query(options, read_view());
    } catch (const Json::exception &) {
        std::cerr << "pm: invalid package view\n";
    } catch (const std::exception &e) {
        std::cerr << "pm: " << e.what() << '\n';
    }
    return 1;
}
