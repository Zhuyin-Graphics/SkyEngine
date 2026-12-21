//
// Copyright 2024 SkyEngine. All rights reserved.
//

#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky {

    template <typename T>
    struct CmdValueTag {
        std::string defaultValue;
        bool        hasDefault = false;
    };

    template <typename T>
    CmdValueTag<T> CmdValue() { return {}; }

    template <typename T>
    CmdValueTag<T> CmdValue(const T &def)
    {
        CmdValueTag<T> tag;
        tag.hasDefault = true;
        std::ostringstream os;
        os << def;
        tag.defaultValue = os.str();
        return tag;
    }

    inline CmdValueTag<std::string> CmdValue(const std::string &def)
    {
        return CmdValueTag<std::string>{def, true};
    }

    inline CmdValueTag<std::string> CmdValue(const char *def)
    {
        return CmdValueTag<std::string>{def, true};
    }

    class CmdParseResult {
    public:
        CmdParseResult() = default;

        bool IsValid() const { return error.empty(); }
        explicit operator bool() const { return IsValid(); }
        const std::string &GetError() const { return error; }

        size_t count(const std::string &name) const
        {
            const auto it = values_.find(name);
            return (it != values_.end() && it->second.set) ? 1 : 0;
        }

        struct Proxy {
            const std::vector<std::string> *raw = nullptr;

            template <typename T>
            bool TryAs(T &out) const;

            template <typename T>
            T as() const
            {
                T value{};
                TryAs(value);
                return value;
            }
        };

        Proxy operator[](const std::string &name) const
        {
            const auto it = values_.find(name);
            if (it == values_.end()) {
                return Proxy{nullptr};
            }
            return Proxy{&it->second.rawValues};
        }

        template <typename T>
        bool TryGetValue(const std::string &name, T &out) const
        {
            const auto it = values_.find(name);
            if (it == values_.end() || !it->second.set) {
                return false;
            }
            return Proxy{&it->second.rawValues}.TryAs(out);
        }

        template <typename T>
        T GetValue(const std::string &name, T fallback = T{}) const
        {
            T out{};
            return TryGetValue(name, out) ? out : fallback;
        }

    private:
        friend class CmdOptions;

        struct Entry {
            bool                     set = false;
            std::vector<std::string> rawValues;
        };
        std::unordered_map<std::string, Entry> values_;
        std::string                            error;
    };

    template <>
    inline bool CmdParseResult::Proxy::TryAs<std::string>(std::string &out) const
    {
        if (raw == nullptr || raw->empty()) {
            return false;
        }
        out = raw->back();
        return true;
    }

    template <>
    inline bool CmdParseResult::Proxy::TryAs<std::vector<std::string>>(std::vector<std::string> &out) const
    {
        if (raw == nullptr) {
            return false;
        }
        out = *raw;
        return true;
    }

    template <>
    inline bool CmdParseResult::Proxy::TryAs<uint32_t>(uint32_t &out) const
    {
        if (raw == nullptr || raw->empty()) {
            return false;
        }
        const std::string &text   = raw->back();
        uint32_t           parsed = 0;
        const auto [ptr, ec]      = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
        if (ec != std::errc() || ptr != text.data() + text.size()) {
            return false;
        }
        out = parsed;
        return true;
    }

    class CmdOptions {
    public:
        CmdOptions(const std::string &program, const std::string &description)
            : program_(program), description_(description) {}

        class OptionAdder {
        public:
            explicit OptionAdder(CmdOptions &opts) : opts_(opts) {}

            OptionAdder &operator()(const std::string &flags, const std::string &desc)
            {
                opts_.AddOpt(flags, desc, false, {}, false);
                return *this;
            }

            template <typename T>
            OptionAdder &operator()(const std::string &flags, const std::string &desc, CmdValueTag<T> tag)
            {
                opts_.AddOpt(flags, desc, true, tag.hasDefault ? tag.defaultValue : std::string{}, tag.hasDefault);
                return *this;
            }

        private:
            CmdOptions &opts_;
        };

        OptionAdder add_options() { return OptionAdder{*this}; }

        void allow_unrecognised_options() { allowUnrecognised_ = true; }

        bool Parse(int argc, const char *const *argv, CmdParseResult &result) const
        {
            result = CmdParseResult{};
            for (const auto &[name, info] : optionMap_) {
                (void)info;
                result.values_[name] = {};
            }

            if (argv == nullptr) {
                return argc <= 1;
            }
            for (int i = 1; i < argc; ++i) {
                if (argv[i] == nullptr) {
                    continue;
                }
                std::string arg = argv[i];
                std::string name;
                std::string val;
                bool        hasVal = false;

                if (arg.size() > 2 && arg[0] == '-' && arg[1] == '-') {
                    const auto eq = arg.find('=');
                    if (eq != std::string::npos) {
                        name   = arg.substr(2, eq - 2);
                        val    = arg.substr(eq + 1);
                        hasVal = true;
                    } else {
                        name = arg.substr(2);
                    }
                } else if (arg.size() >= 2 && arg[0] == '-' && arg[1] != '-') {
                    const std::string shortKey = arg.substr(1, 1);
                    const auto        it       = shortToLong_.find(shortKey);
                    if (it != shortToLong_.end()) {
                        name = it->second;
                        if (arg.size() > 2) {
                            val    = arg.substr(2);
                            hasVal = true;
                        }
                    } else if (!allowUnrecognised_) {
                        result.error = "Unknown option: " + arg;
                        return false;
                    } else {
                        continue;
                    }
                } else {
                    continue;
                }

                const auto optIt = optionMap_.find(name);
                if (optIt == optionMap_.end()) {
                    if (!allowUnrecognised_) {
                        result.error = "Unknown option: --" + name;
                        return false;
                    }
                    continue;
                }

                auto &entry = result.values_[name];
                entry.set   = true;

                if (optIt->second.takesValue && !hasVal) {
                    if (i + 1 < argc) {
                        val = argv[++i];
                    }
                    hasVal = true;
                }

                if (hasVal) {
                    entry.rawValues.push_back(val);
                }
            }

            for (const auto &[optName, info] : optionMap_) {
                auto &entry = result.values_[optName];
                if (!entry.set && info.hasDefault) {
                    entry.set = true;
                    entry.rawValues.push_back(info.defaultValue);
                }
            }

            return true;
        }

        bool Parse(int argc, char **argv, CmdParseResult &result) const
        {
            return Parse(argc, const_cast<const char *const *>(argv), result);
        }

        CmdParseResult parse(int argc, const char *const *argv) const
        {
            CmdParseResult result;
            Parse(argc, argv, result);
            return result;
        }

        CmdParseResult parse(int argc, char **argv) const
        {
            return parse(argc, const_cast<const char *const *>(argv));
        }

        std::string help() const
        {
            std::ostringstream os;
            os << program_ << " - " << description_ << "\n\nOptions:\n";
            for (const auto &info : optionList_) {
                os << "  ";
                if (!info.shortName.empty()) {
                    os << "-" << info.shortName << ", ";
                } else {
                    os << "    ";
                }
                os << "--" << info.longName;
                if (info.takesValue) {
                    os << " <value>";
                }
                if (info.hasDefault) {
                    os << " [=" << info.defaultValue << "]";
                }
                os << "\t" << info.description << "\n";
            }
            return os.str();
        }

    private:
        void AddOpt(const std::string &flags, const std::string &desc, bool takesValue,
                    const std::string &defaultValue = {}, bool hasDefault = false)
        {
            std::string shortName, longName;
            const auto  comma = flags.find(',');
            if (comma != std::string::npos) {
                shortName = Trim(flags.substr(0, comma));
                longName  = Trim(flags.substr(comma + 1));
            } else {
                longName = Trim(flags);
            }

            OptionInfo info{shortName, longName, desc, takesValue, defaultValue, hasDefault};
            optionMap_[longName] = info;
            optionList_.push_back(info);
            if (!shortName.empty()) {
                shortToLong_[shortName] = longName;
            }
        }

        static std::string Trim(const std::string &s)
        {
            const auto start = s.find_first_not_of(' ');
            if (start == std::string::npos) return {};
            const auto end = s.find_last_not_of(' ');
            return s.substr(start, end - start + 1);
        }

        struct OptionInfo {
            std::string shortName;
            std::string longName;
            std::string description;
            bool        takesValue = false;
            std::string defaultValue;
            bool        hasDefault = false;
        };

        std::string                                  program_;
        std::string                                  description_;
        std::unordered_map<std::string, OptionInfo>  optionMap_;
        std::vector<OptionInfo>                      optionList_;
        std::unordered_map<std::string, std::string> shortToLong_;
        bool                                         allowUnrecognised_ = false;
    };

} // namespace sky
