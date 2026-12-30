#include "mortalsc/cli_args.h"

namespace mortalsc {

std::string EscapeWindowsCommandLineArg(const std::string& argUtf8) {
    std::string out;
    out.reserve(argUtf8.size() + 2);
    out.push_back('"');
    size_t backslashes = 0;
    for (char c : argUtf8) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') {
            // 2n + 1 backslashes: n escaped pairs, then the escaped quote.
            out.append(backslashes * 2 + 1, '\\');
            backslashes = 0;
            out.push_back('"');
            continue;
        }
        out.append(backslashes, '\\');
        backslashes = 0;
        out.push_back(c);
    }
    // A trailing run is only doubled (the closing quote is ours, not escaped).
    out.append(backslashes * 2, '\\');
    out.push_back('"');
    return out;
}

bool SubstitutePromptTemplateArg(const std::string& cmdUtf8, const std::string& promptUtf8, std::string& outUtf8) {
    static const std::string kQuoted = "\"{prompt}\"";
    static const std::string kBare = "{prompt}";
    if (cmdUtf8.find(kBare) == std::string::npos) {
        outUtf8 = cmdUtf8;
        return false;
    }
    const std::string escaped = EscapeWindowsCommandLineArg(promptUtf8);
    outUtf8.clear();
    outUtf8.reserve(cmdUtf8.size() + escaped.size());
    size_t i = 0;
    while (i < cmdUtf8.size()) {
        if (cmdUtf8.compare(i, kQuoted.size(), kQuoted) == 0) {
            outUtf8 += escaped;
            i += kQuoted.size();
            continue;
        }
        if (cmdUtf8.compare(i, kBare.size(), kBare) == 0) {
            outUtf8 += escaped;
            i += kBare.size();
            continue;
        }
        outUtf8.push_back(cmdUtf8[i]);
        ++i;
    }
    return true;
}

} // namespace mortalsc
