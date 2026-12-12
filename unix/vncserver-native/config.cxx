// SPDX-License-Identifier: GPL-2.0-or-later
// Native port of unix/vncserver and KasmVNC modules. Original launcher:
// Copyright 1999 AT&T; 2002-2005 RealVNC; 2002-2003 Constantin Kaplinsky;
// 2005-2006 Sun Microsystems; 2009-2010 D. R. Commander.
#include "config.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <regex>
#include <stdexcept>
#include <yaml.h>

extern char **environ;
namespace launcher {
#include "settings.inc"
#include "timezone-links.inc"
    const std::set<std::string> &windowsOnlyOptions() {
        static const std::set<std::string> names{
            "SessionMode", "Output", "VirtualDisplaySize", "VirtualDisplayGpu", "VirtualDisplayWatchdog", "SsoMode"};
        return names;
    }
    namespace {
        constexpr std::size_t maxConfigBytes = 4 * 1024 * 1024;
        constexpr const char *envGate = "server.allow_environment_variables_to_override_config_settings";
        const Node absent;
        std::vector<std::string> parts(const std::string &name) {
            std::vector<std::string> result;
            std::size_t begin = 0, end;
            while ((end = name.find('.', begin)) != std::string::npos) {
                result.push_back(name.substr(begin, end - begin));
                begin = end + 1;
            }
            result.push_back(name.substr(begin));
            return result;
        }
        // Accepted for older configurations but ignored, as in unix/vncserver.
        const std::set<std::string> deprecatedKeys{"network.udp.port", "network.udp.payload_size"};
        std::set<std::string> knownKeys() {
            std::set<std::string> result{envGate, "command_line.prompt"};
            result.insert(deprecatedKeys.begin(), deprecatedKeys.end());
            for (const auto &option: options())
                for (const auto &key: option.keys)
                    result.insert(key.name);
            return result;
        }
        struct Parser {
            yaml_parser_t value{};
            std::string_view source;
            Parser() {
                if (!yaml_parser_initialize(&value))
                    throw std::bad_alloc();
            }
            ~Parser() {
                yaml_parser_delete(&value);
            }
            Parser(const Parser &) = delete;
            Parser &operator=(const Parser &) = delete;
        };
        struct Event {
            yaml_event_t value{};
            explicit Event(Parser &parser) {
                if (!yaml_parser_parse(&parser.value, &value))
                    throw std::runtime_error(
                        "Invalid YAML: " + std::string(parser.value.problem ? parser.value.problem : "parse error"));
            }
            ~Event() {
                yaml_event_delete(&value);
            }
            Event(const Event &) = delete;
            Event &operator=(const Event &) = delete;
        };
        std::size_t byteOffset(std::string_view source, std::size_t characters) {
            std::size_t offset = 0;
            for (; offset < source.size(); ++offset) {
                if ((static_cast<unsigned char>(source[offset]) & 0xC0) != 0x80) {
                    if (characters == 0)
                        break;
                    --characters;
                }
            }
            return offset;
        }
        Node readNode(Parser &parser, Event &event, unsigned depth) {
            if (depth > 64)
                throw std::runtime_error("YAML nesting exceeds 64 levels");
            Node out;
            switch (event.value.type) {
                case YAML_SCALAR_EVENT:
                {
                    const auto &s = event.value.data.scalar;
                    if (s.anchor || s.tag)
                        throw std::runtime_error("YAML tags and anchors are not supported");
                    std::string text(reinterpret_cast<const char *>(s.value), s.length);
                    if (text.find('\0') != std::string::npos)
                        throw std::runtime_error("NUL in configuration value");
                    if (s.style == YAML_PLAIN_SCALAR_STYLE && (text.empty() || text == "~"))
                        return out;
                    return Node(std::move(text));
                }
                case YAML_SEQUENCE_START_EVENT:
                    if (event.value.data.sequence_start.anchor || event.value.data.sequence_start.tag)
                        throw std::runtime_error("YAML tags and anchors are not supported");
                    out.kind = Node::Kind::Sequence;
                    for (;;) {
                        Event child(parser);
                        if (child.value.type == YAML_SEQUENCE_END_EVENT) {
                            if (event.value.data.sequence_start.style == YAML_FLOW_SEQUENCE_STYLE &&
                                !out.sequence.empty()) {
                                const auto begin = byteOffset(parser.source, event.value.start_mark.index);
                                const auto end = byteOffset(parser.source, child.value.end_mark.index);
                                return Node(std::string(parser.source.substr(begin, end - begin)));
                            }
                            break;
                        }
                        out.sequence.push_back(readNode(parser, child, depth + 1));
                    }
                    return out;
                case YAML_MAPPING_START_EVENT:
                    if (event.value.data.mapping_start.anchor || event.value.data.mapping_start.tag)
                        throw std::runtime_error("YAML tags and anchors are not supported");
                    out.kind = Node::Kind::Map;
                    for (;;) {
                        Event key(parser);
                        if (key.value.type == YAML_MAPPING_END_EVENT) {
                            if (event.value.data.mapping_start.style == YAML_FLOW_MAPPING_STYLE && !out.map.empty())
                                throw std::runtime_error("YAML flow mappings are not supported");
                            break;
                        }
                        if (key.value.type != YAML_SCALAR_EVENT)
                            throw std::runtime_error("YAML mapping key must be text");
                        std::string name(
                            reinterpret_cast<const char *>(key.value.data.scalar.value), key.value.data.scalar.length);
                        Event value(parser);
                        if (out.map.contains(name))
                            std::cerr << "Duplicate YAML key: " << name << " (last value wins)\n";
                        out.map[name] = readNode(parser, value, depth + 1);
                    }
                    return out;
                default:
                    throw std::runtime_error("Unsupported YAML node");
            }
        }
        Node readYaml(const std::string &file) {
            std::ifstream stream(file, std::ios::binary);
            if (!stream)
                throw std::runtime_error("Couldn't load config: " + file);
            std::string contents;
            char buffer[8192];
            while (stream.read(buffer, sizeof(buffer)) || stream.gcount()) {
                contents.append(buffer, static_cast<std::size_t>(stream.gcount()));
                if (contents.size() > maxConfigBytes)
                    throw std::runtime_error("Configuration exceeds 4 MiB: " + file);
            }
            if (contents.starts_with("\xEF\xBB\xBF"))
                contents.erase(0, 3);
            Parser parser;
            parser.source = contents;
            yaml_parser_set_input_string(
                &parser.value, reinterpret_cast<const unsigned char *>(contents.data()), contents.size());
            Event start(parser);
            Event doc(parser);
            if (doc.value.type == YAML_STREAM_END_EVENT) {
                Node empty;
                empty.kind = Node::Kind::Map;
                return empty;
            }
            Event value(parser);
            Node root = readNode(parser, value, 0);
            if (!root.present())
                root.kind = Node::Kind::Map;
            if (root.kind != Node::Kind::Map)
                throw std::runtime_error("Config must be a YAML mapping: " + file);
            // YAML::Tiny's launcher reads only document zero.
            return root;
        }
        void merge(Node &into, const Node &other) {
            if (into.kind == Node::Kind::Map && other.kind == Node::Kind::Map) {
                for (const auto &[key, value]: other.map)
                    merge(into.map[key], value);
            } else
                into = other;
        }
        void trimSections(Node &node, const std::string &path, const std::set<std::string> &keys) {
            if (node.kind != Node::Kind::Map)
                return;
            for (auto it = node.map.begin(); it != node.map.end();) {
                const std::string child = path.empty() ? it->first : path + "." + it->first;
                trimSections(it->second, child, keys);
                bool section = std::any_of(
                    keys.begin(), keys.end(), [&](const auto &key) { return key.starts_with(child + "."); });
                if (section &&
                    (!it->second.present() || (it->second.kind == Node::Kind::Map && it->second.map.empty())))
                    it = node.map.erase(it);
                else
                    ++it;
            }
        }
        void leafKeys(const Node &n, const std::string &path, std::vector<std::string> &out) {
            if (n.kind == Node::Kind::Map)
                for (const auto &[k, v]: n.map)
                    leafKeys(v, path.empty() ? k : path + "." + k, out);
            else
                out.push_back(path);
        }
        bool matches(const std::string &text, const std::string &pattern) {
            // Patterns come only from settings metadata and fixed validators,
            // never from configuration values. Reuse them without shared mutation.
            static thread_local std::map<std::string, std::regex> patterns;
            return std::regex_search(text, patterns.try_emplace(pattern, pattern).first->second);
        }
        std::string scalar(const Config &config, const std::string &key) {
            return join(config.get(key).values(), ",");
        }
        bool validIp(std::string value) {
            if (value == "auto")
                return true;
            unsigned char address[16];
            // Preserve the Perl launcher's decimal IPv4 grammar, including
            // leading zeroes and its optional final dot (not inet_pton's grammar).
            static const std::regex ipv4(R"(^((25[0-5]|2[0-4][0-9]|[01]?[0-9][0-9]?)(\.|$)){4}$)");
            if (std::regex_match(value, ipv4))
                return true;
            auto scope = value.find('%');
            if (scope != std::string::npos)
                value.resize(scope);
            return inet_pton(AF_INET6, value.c_str(), address) == 1;
        }
        std::string errorFor(const Config &c, const Key &k, const std::string &value) {
            if (k.type == "INT" && !matches(value, "^-?[0-9]+$"))
                return "must be an integer";
            if (k.type == "BOOLEAN" && !matches(value, "^(true|false)$"))
                return "must be true or false";
            if (!k.allowed.empty() && std::find(k.allowed.begin(), k.allowed.end(), value) == k.allowed.end())
                return "must be one of [" + join(k.allowed, ", ") + "]";
            if (!k.pattern.empty() && !matches(value, k.pattern))
                return k.error;
            switch (k.rule) {
            case Key::Rule::None:
                break;
            case Key::Rule::IpAddress: {
                if (!validIp(value))
                    return k.error;
                break;
            }
            case Key::Rule::BracketedIpv6: {
                // Matches Xvnc's StunServer parser: a bracketed host is an IPv6 literal, no scope id.
                const auto open = value.find('[');
                const auto close = value.find(']');
                unsigned char address[16];
                if (open != std::string::npos &&
                    (close == std::string::npos ||
                        inet_pton(AF_INET6, value.substr(open + 1, close - open - 1).c_str(), address) != 1))
                    return k.error;
                break;
            }
            case Key::Rule::OptionKeys: {
                // Windows-only settings are read once at startup and are
                // not Xvnc parameters, so clients can never override them.
                bool found = false;
                for (const auto &option: options())
                    for (const auto &key: option.keys)
                        found |= key.name == value && !windowsOnlyOptions().contains(option.name);
                if (!found) {
                    std::vector<std::string> names;
                    for (const auto &option: options())
                        for (const auto &key: option.keys)
                            if (!windowsOnlyOptions().contains(option.name))
                                names.push_back(key.name);
                    return "must be one of [" + join(names, ", ") + "]";
                }
                break;
            }
            case Key::Rule::ExcludesWatermarkImage:
                if (c.get("data_loss_prevention.watermark.image").present())
                    return k.error;
                break;
            case Key::Rule::FontSize:
            case Key::Rule::TextAngle: {
                bool size = k.rule == Key::Rule::FontSize;
                if (!matches(value, size ? "^[0-9]+$" : "^-?[0-9]+$"))
                    return k.error;
                try {
                    auto number = std::stoll(value);
                    if (number < (size ? 8 : -359) || number > (size ? 256 : 359))
                        return k.error;
                } catch (...) {
                    return k.error;
                }
                break;
            }
            case Key::Rule::TimezoneName: {
                try {
                    timezoneOffset(value);
                } catch (...) {
                    return k.error;
                }
                break;
            }
            case Key::Rule::NeedsVerticalScroll:
                if (value != "false" && scalar(c, "encoding.scrolling.detect_vertical_scrolling") != "true")
                    return k.error;
                break;
            }
            return {};
        }
        bool hasValue(const Config &c, const std::string &key) {
            return !scalar(c, key).empty();
        }
        bool truthy(const std::string &v) {
            std::string l = v;
            std::transform(l.begin(), l.end(), l.begin(), [](unsigned char ch) { return std::tolower(ch); });
            return l == "1" || l == "true" || l == "on" || l == "yes";
        }
        // Same rules as unix/vncserver's TURN ConfigSettings.
        std::vector<std::string> turnErrors(const Config &c, const std::map<std::string, std::string> &cli) {
            std::vector<std::string> errors;
            const auto effective = [&](const char *param, const char *key) -> std::string {
                if (auto it = cli.find(param); it != cli.end())
                    return it->second;
                return scalar(c, key);
            };
            const std::string server = effective("turnserver", "network.udp.turn_server");
            const bool staticTurn = !server.empty() && server != "auto";
            const bool dynamicTurn = !effective("turncredentialurl", "network.udp.turn_credential_url").empty();
            const bool haveUser = !effective("turnusername", "network.udp.turn_username").empty();
            const bool haveCredential = !effective("turncredential", "network.udp.turn_credential").empty() ||
                                        !(cli.contains("turncredentialfile") ? cli.at("turncredentialfile")
                                                                              : std::string{})
                                             .empty();
            if (staticTurn && !dynamicTurn && (!haveUser || !haveCredential))
                errors.push_back("network.udp.turn_server '" + server +
                                 "': requires network.udp.turn_username and network.udp.turn_credential unless "
                                 "network.udp.turn_credential_url is set");
            const bool forceTurn = cli.contains("forceturn") ? truthy(cli.at("forceturn"))
                                                             : scalar(c, "network.udp.force_turn") == "true";
            if (forceTurn && !staticTurn && !dynamicTurn)
                errors.push_back("network.udp.force_turn 'true': requires network.udp.turn_server or "
                                 "network.udp.turn_credential_url when enabled");
            return errors;
        }
    } // namespace

    std::vector<std::string> Node::values() const {
        if (kind == Kind::Null)
            return {};
        if (kind == Kind::Scalar)
            return {text};
        if (kind != Kind::Sequence)
            throw std::runtime_error("Expected scalar or list, got mapping");
        std::vector<std::string> result;
        for (const auto &item: sequence) {
            if (item.kind == Kind::Sequence)
                throw std::runtime_error("Nested lists are not valid setting values");
            result.push_back(item.kind == Kind::Map ? "<mapping>" : item.text);
        }
        return result;
    }
    std::string join(const std::vector<std::string> &strings, const std::string &separator) {
        std::string out;
        for (std::size_t i = 0; i < strings.size(); ++i) {
            if (i)
                out += separator;
            out += strings[i];
        }
        return out;
    }
    std::string boolean(std::string value) {
        return value == "true" ? "1" : value == "false" ? "0" : value;
    }
    std::string interpolate(std::string text) {
        static const std::regex pattern(R"(\$\{(\w+)\})");
        std::set<std::string> seen;
        std::smatch match;
        for (unsigned i = 0; std::regex_search(text, match, pattern); ++i) {
            if (i == 256 || text.size() > maxConfigBytes || !seen.insert(text).second)
                throw std::runtime_error("Environment interpolation cycle or size limit");
            const char *value = std::getenv(match[1].str().c_str());
            text.replace(static_cast<std::size_t>(match.position()),
                static_cast<std::size_t>(match.length()),
                value ? value : "");
        }
        return text;
    }
    const Node &Config::get(const std::string &path) const {
        const Node *node = &root;
        for (const auto &key: parts(path)) {
            if (node->kind != Node::Kind::Map)
                return absent;
            auto found = node->map.find(key);
            if (found == node->map.end())
                return absent;
            node = &found->second;
        }
        return *node;
    }
    void Config::set(const std::string &path, Node value) {
        Node *node = &root;
        for (const auto &key: parts(path)) {
            node->kind = Node::Kind::Map;
            node = &node->map[key];
        }
        *node = std::move(value);
    }
    void Config::load(const std::vector<std::string> &files, const std::string &optionalFile) {
        root.kind = Node::Kind::Map;
        for (const auto &file: files) {
            if (file == optionalFile && !std::ifstream(file))
                continue;
            auto next = readYaml(file);
            trimSections(next, "", knownKeys());
            merge(root, next);
        }
    }
    void Config::environment(bool debug, bool validationOutput) {
        const auto keys = knownKeys();
        auto interpolateAll = [&]() {
            for (const auto &key: keys) {
                if (key == envGate)
                    continue;
                Node node = get(key);
                if (node.kind == Node::Kind::Scalar)
                    node.text = interpolate(node.text);
                else if (node.kind == Node::Kind::Sequence) {
                    for (auto &item: node.sequence)
                        if (item.kind == Node::Kind::Scalar)
                            item.text = interpolate(item.text);
                } else
                    continue;
                set(key, std::move(node));
            }
        };
        if (get(envGate).kind == Node::Kind::Scalar && get(envGate).text == "true") {
            std::map<std::string, std::string> envNames;
            for (const auto &key: keys)
                if (key != envGate) {
                    std::string name = "KVNC_" + key;
                    for (auto &c: name)
                        c = c == '.' ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    envNames[name] = key;
                }
            std::vector<std::string> unsupported;
            for (char **item = environ; *item; ++item) {
                std::string entry(*item);
                auto equals = entry.find('=');
                auto name = entry.substr(0, equals);
                if (!name.starts_with("KVNC_"))
                    continue;
                auto found = envNames.find(name);
                if (found == envNames.end())
                    unsupported.push_back(name);
                else {
                    if (debug)
                        std::cerr << "Overriding " << found->second << " with " << name << "\n";
                    set(found->second, Node(entry.substr(equals + 1)));
                }
            }
            // Keep unsupported-variable errors after setting validation, like the reference.
            if (!unsupported.empty()) {
                interpolateAll();
                validate(validationOutput, false);
                if (validationOutput)
                    std::cerr << "Unsupported config env vars found:\n" << join(unsupported, "\n") << "\n\n";
                throw Exit{1};
            }
        }
        interpolateAll();
    }
    std::map<std::string, std::string> cliParameters(const std::vector<std::string> &pass) {
        static const std::set<std::string> booleans{"forceturn", "turncredentialskipverify"};
        std::map<std::string, std::string> result;
        for (size_t i = 0; i < pass.size(); ++i) {
            const auto &arg = pass[i];
            if (!arg.starts_with('-'))
                continue;
            std::string name = arg.substr(arg.starts_with("--") ? 2 : 1);
            std::string value;
            const auto eq = name.find('=');
            const bool inlineValue = eq != std::string::npos;
            if (inlineValue) {
                value = name.substr(eq + 1);
                name.resize(eq);
            }
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::tolower(ch); });
            if (!inlineValue) {
                if (booleans.contains(name))
                    value = "1";
                else if (i + 1 < pass.size())
                    value = pass[++i];
            }
            result[name] = value;
        }
        return result;
    }
    void Config::validate(bool output, bool includeUnknown, const std::map<std::string, std::string> &cliParams) const {
        auto definitions = options();
        definitions.push_back({"prompt", {{"command_line.prompt", "BOOLEAN", "", "", {}}}});
        definitions.push_back({"environment", {{envGate, "BOOLEAN", "", "", {}}}});
        for (const auto &option: definitions) {
            std::vector<std::string> errors;
            auto count = std::count_if(
                option.keys.begin(), option.keys.end(), [&](const auto &key) { return get(key.name).present(); });
            if (count && count != static_cast<long>(option.keys.size())) {
                std::vector<std::string> names;
                for (const auto &k: option.keys)
                    names.push_back(k.name);
                errors.push_back(join(names, ", ") + ": either all keys or none must be present");
            }
            for (const auto &key: option.keys) {
                const auto &node = get(key.name);
                if (!node.present() || (node.kind == Node::Kind::Scalar && node.text.empty()))
                    continue;
                // Perl's type validators inspect the whole value, while enum/pattern
                // validators inspect each element. A typed setting cannot be a list.
                const bool composite = node.kind != Node::Kind::Scalar;
                auto values = node.kind == Node::Kind::Map ? std::vector<std::string>{"<mapping>"} : node.values();
                const auto displayValue = join(values, ", ");
                auto addError = [&](const std::string &error) {
                    if (!error.empty())
                        errors.push_back(key.name + " '" + displayValue + "': " + error);
                };
                Key custom = key;
                custom.type = "ANY";
                if (key.type == "INT" || key.type == "BOOLEAN") {
                    // Check only the primitive type here, without callback validation.
                    const auto &text = node.text;
                    if (composite ||
                        (key.type == "INT" ? !matches(text, "^-?[0-9]+$") : !matches(text, "^(true|false)$")))
                        addError(key.type == "INT" ? "must be an integer" : "must be true or false");
                }
                for (const auto &value: values)
                    addError(errorFor(*this, custom, value));
            }
            // Perl stringifies references here (HASH/ARRAY plus a process address).
            // Such values cannot describe a stable Xvnc argument. Reject them explicitly.
            for (const auto &key: option.keys) {
                const auto &node = get(key.name);
                if (node.kind == Node::Kind::Sequence &&
                    (std::any_of(node.sequence.begin(),
                         node.sequence.end(),
                         [](const auto &item) { return item.kind == Node::Kind::Map; }) ||
                        option.name == "Log" || option.name == "UnixRelay"))
                    errors.push_back(key.name + ": expected a scalar value, not a nested or compound list");
            }
            if (!errors.empty()) {
                if (output)
                    std::cerr << "config errors:\n" << join(errors, "\n") << "\n\n";
                throw Exit{1};
            }
        }
        if (auto errors = turnErrors(*this, cliParams); !errors.empty()) {
            if (output)
                std::cerr << "config errors:\n" << join(errors, "\n") << "\n\n";
            throw Exit{1};
        }
        if (!includeUnknown)
            return;
        auto known = knownKeys();
        std::vector<std::string> all, unknown;
        leafKeys(root, "", all);
        for (const auto &key: all) {
            if (deprecatedKeys.contains(key))
                std::cerr << "Config key " << key << " is deprecated and has no effect; remove it from your kasmvnc.yaml\n";
            else if (!known.contains(key))
                unknown.push_back(key);
        }
        if (!unknown.empty()) {
            if (output)
                std::cerr << "Unsupported config keys found:\n" << join(unknown, "\n") << "\n\n";
            throw Exit{1};
        }
    }
    int timezoneOffset(const std::string &name) {
        // The launcher is single threaded. Always restore TZ before spawning helpers.
        if (name == "floating" || name == "UTC")
            return 0;
        static const std::regex offsetPattern(R"(^[+-]?([0-9]{4}([0-9]{2})?|[0-9]{2}:[0-9]{2}(:[0-9]{2})?)$)");
        if (std::regex_match(name, offsetPattern)) {
            std::string digits;
            for (unsigned char c : name)
                if (std::isdigit(c)) digits += c;
            int hours = std::stoi(digits.substr(0, 2)), minutes = std::stoi(digits.substr(2, 2));
            int seconds = digits.size() == 6 ? std::stoi(digits.substr(4, 2)) : 0;
            if (hours > 23 || minutes > 59 || seconds > 59)
                throw std::runtime_error("Invalid timezone");
            return (name[0] == '-' ? -1 : 1) * (hours * 3600 + minutes * 60 + seconds);
        }
        std::string zone = name;
        if (auto alias = timezoneLinks.find(zone); alias != timezoneLinks.end())
            zone = alias->second;
#ifdef _WIN32
        // No zoneinfo tree or POSIX TZ on Windows: use the C++20 time zone
        // database (backed by the system ICU data).
        try {
            const std::chrono::time_zone *tz =
                zone == "local" ? std::chrono::current_zone() : std::chrono::locate_zone(zone);
            return static_cast<int>(tz->get_info(std::chrono::system_clock::now()).offset.count());
        } catch (const std::exception &) {
            throw std::runtime_error("Invalid timezone");
        }
#else
        if (zone != "local") {
            if (zone.empty() || zone.front() == '/' || zone.find("..") != std::string::npos ||
                zone.starts_with("posix/") || zone.starts_with("right/"))
                throw std::runtime_error("Invalid timezone");
            // A regular file alone is insufficient: zone.tab and leapseconds
            // are metadata, not timezones. Require the actual TZif file magic.
            std::ifstream file("/usr/share/zoneinfo/" + zone, std::ios::binary);
            char magic[4]{};
            if (!file.read(magic, sizeof magic) || std::string(magic, 4) != "TZif")
                throw std::runtime_error("Invalid timezone");
        }
        const char *old = std::getenv("TZ");
        std::optional<std::string> saved;
        if (old)
            saved = old;
        if (zone != "local")
            setenv("TZ", (":" + zone).c_str(), 1);
        tzset();
        std::time_t now = std::time(nullptr);
        std::tm result{};
        bool valid = localtime_r(&now, &result) != nullptr;
        if (saved)
            setenv("TZ", saved->c_str(), 1);
        else
            unsetenv("TZ");
        tzset();
        if (!valid)
            throw std::runtime_error("Cannot resolve timezone");
        return static_cast<int>(result.tm_gmtoff);
#endif
    }
    std::vector<Argument> arguments(const Config &c, Context &context, const std::set<std::string> &supplied) {
        std::vector<Argument> out;
        auto value = [&](const std::string &key) { return scalar(c, key); };
        auto protocol =
            c.get("network.protocol").kind == Node::Kind::Scalar ? value("network.protocol") : std::string{};
        for (const auto &option: options()) {
            const auto &name = option.name;
            if (supplied.contains("-" + name))
                continue;
            // A shared kasmvnc.yaml may carry Windows settings; Xvnc would
            // reject them as unknown parameters.
            if (!context.windowsServer && windowsOnlyOptions().contains(name))
                continue;
            if (c.get("network.protocol").present() && protocol != "http" && name != "noWebsocket" && name != "auth" &&
                name != "desktop" && name != "fp" && name != "geometry")
                continue;
            bool present = std::any_of(
                option.keys.begin(), option.keys.end(), [&](const auto &key) { return c.get(key.name).present(); });
            const auto firstValues = c.get(option.keys.front().name).values();
            const bool firstDefined = !firstValues.empty();
            const std::string v = firstDefined ? firstValues.front() : "";
            if (name == "auth" || name == "desktop")
                present = true;
            if (name == "fp")
                present = (firstDefined && v != "auto") || !context.fontPath.empty();
            if (!present)
                continue;
            if (name == "noWebsocket" && protocol != "vnc")
                continue;
            // An empty Windows setting means "use the server default".
            if (windowsOnlyOptions().contains(name) && v.empty())
                continue;
            if (name == "AlwaysShared" && v != "shared")
                continue;
            if (name == "NeverShared" && v != "exclusive")
                continue;
            if ((name == "ZlibLevel" || name == "PublicIP" || name == "StunServer" || name == "DLP_WatermarkFont") &&
                (v == "auto" || !firstDefined))
                continue;
            if ((name == "TurnServer" || name == "TurnUsername" || name == "TurnCredential" ||
                    name == "TurnCredentialUrl" || name == "TurnCredentialCaFile") &&
                (v.empty() || (name == "TurnServer" && v == "auto")))
                continue;
            if (name == "TurnCredential") {
                if (supplied.contains("-TurnCredentialFile"))
                    continue;
                out.push_back({"-TurnCredentialFile", ArgumentKind::OptionName});
                out.push_back({context.turnCredentialFile});
                continue;
            }
            if ((name == "DetectScrolling" || name == "DetectHorizontal" || name == "hw3d" ||
                    name == "AllowOverride") &&
                v != "true")
                continue;
            std::vector<std::string> vals;
            for (const auto &key: option.keys)
                for (auto item: c.get(key.name).values())
                    vals.push_back(boolean(item));
            std::string derived = join(vals, ",");
            const std::set<std::string> firstValueOptions{"depth",
                "websocketPort",
                "IdleTimeout",
                "DLP_ClipDelay",
                "DLP_ClipSendMax",
                "DLP_ClipAcceptMax",
                "DLP_KeyRateLimit",
                "RectThreads",
                "fp",
                "MaxDisconnectionTime",
                "MaxConnectionTime",
                "MaxIdleTime",
                "auth",
                "desktop",
                "udpFullFrameFrequency"};
            if (firstValueOptions.contains(name))
                derived = v;
            if (name == "geometry" || name == "MaxVideoResolution")
                derived = value(option.keys[0].name) + "x" + value(option.keys[1].name);
            if (name == "websocketPort" && (v == "auto" || !firstDefined))
                derived = std::to_string(8443 + context.display);
            if (name == "AlwaysShared" || name == "NeverShared" || name == "noWebsocket")
                derived = "1";
            if (name == "DisconnectClients")
                derived = v == "true" ? "1" : "0";
            if (name == "UnixRelay")
                derived = value(option.keys[0].name) + ":" + value(option.keys[1].name);
            if (name == "Log")
                derived = (value(option.keys[0].name) == "all" ? "*" : value(option.keys[0].name)) + ":" +
                          (value(option.keys[1].name) == "logfile" ? "stdout" : value(option.keys[1].name)) + ":" +
                          value(option.keys[2].name);
            if (name == "DLP_Region")
                derived = value(option.keys[1].name) + "," + value(option.keys[0].name) + "," +
                          value(option.keys[2].name) + "," + value(option.keys[3].name);
            if (v == "never" && (name == "IdleTimeout" || name == "MaxDisconnectionTime" ||
                                    name == "MaxConnectionTime" || name == "MaxIdleTime"))
                derived = "0";
            if ((v == "none" && (name == "DLP_ClipDelay" || name == "udpFullFrameFrequency")) ||
                (v == "unlimited" &&
                    (name == "DLP_ClipSendMax" || name == "DLP_ClipAcceptMax" || name == "DLP_KeyRateLimit")) ||
                (v == "auto" && name == "RectThreads"))
                derived = "0";
            if (name == "VideoArea" || name == "ScrollDetectLimit")
                derived = v.substr(0, v.size() - 1);
            if (name == "PrintVideoArea")
                derived = v == "off" ? "0" : v == "info" ? "1" : v;
            if (name == "VideoScaling")
                derived = v == "nearest" ? "0" : v == "bilinear" ? "1" : v == "progressive_bilinear" ? "2" : v;
            if (name == "CompareFB")
                derived = v == "off" ? "0" : v == "always" ? "1" : v == "auto" ? "2" : v;
            if (name == "IgnoreClientSettingsKasm")
                derived = v == "true" ? "0" : v == "false" ? "1" : v;
            if (name == "fp" && (v == "auto" || !firstDefined))
                derived = context.fontPath;
            if (name == "auth" && (v == "auto" || !firstDefined))
                derived = context.authority;
            if (name == "desktop") {
                if (!firstDefined || v == "default")
                    derived = context.desktop;
                else
                    context.desktop = derived;
            }
            if (name == "DLP_WatermarkTimeOffsetMinutes") {
                if (v.empty()) {
                    std::cerr << "Invalid empty timezone name\n";
                    throw Exit{1};
                }
                double offset = timezoneOffset(v) / 60.0;
                derived = std::to_string(offset);
                while (derived.ends_with('0'))
                    derived.pop_back();
                if (derived.ends_with('.'))
                    derived.pop_back();
            }
            if (name == "AllowOverride") {
                std::vector<std::string> names;
                for (const auto &key: c.get(option.keys[1].name).values()) {
                    bool found = false;
                    for (const auto &candidate: options()) {
                        for (const auto &k: candidate.keys)
                            if (k.name == key) {
                                names.push_back(candidate.name);
                                found = true;
                                break;
                            }
                        if (found)
                            break;
                    }
                }
                derived = join(names, ",");
            }
            if (name == "http-header") {
                for (const auto &header: c.get(option.keys[0].name).values()) {
                    out.push_back({"-http-header", ArgumentKind::OptionName});
                    out.push_back({header});
                }
                continue;
            }
            out.push_back({"-" + name, ArgumentKind::OptionName});
            const bool undefinedDerived =
                !firstDefined &&
                (name == "IdleTimeout" || name == "MaxDisconnectionTime" || name == "MaxConnectionTime" ||
                    name == "MaxIdleTime" || name == "DLP_ClipDelay" || name == "DLP_ClipSendMax" ||
                    name == "DLP_ClipAcceptMax" || name == "DLP_KeyRateLimit" || name == "RectThreads" ||
                    name == "udpFullFrameFrequency" || name == "PrintVideoArea" || name == "VideoArea" ||
                    name == "ScrollDetectLimit" || name == "VideoScaling" || name == "CompareFB");
            if (name != "hw3d" && !undefinedDerived && !(name == "depth" && v.empty()))
                out.push_back({derived});
        }
        return out;
    }
} // namespace launcher
