#pragma once

#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// Windows command-line argument quoting (v0.15 assistant CLI provider).
//
// CreateProcessW takes ONE command-line string that the child splits again
// with CommandLineToArgvW / MSVCRT rules. A user text that is placed into that
// string (the assistant prompt) must therefore be quoted with exactly those
// rules, otherwise a quote inside the text ends the argument and the rest is
// parsed as new arguments (command injection through a prompt).
// ---------------------------------------------------------------------------

// Quotes `arg` as ONE argument: surrounded by double quotes, every backslash
// run in front of a quote doubled and the quote escaped with a backslash, a
// trailing backslash run doubled. The empty string becomes "".
std::string EscapeWindowsCommandLineArg(const std::string& argUtf8);

// Substitutes the `{prompt}` placeholder of a CLI command template with the
// safely quoted prompt. A quoted `"{prompt}"` becomes the quoted argument (no
// double quoting); a bare `{prompt}` becomes one quoted argument. The scan is
// single-pass, so a prompt that itself contains the text "{prompt}" is never
// substituted twice. Returns false (and copies `cmd` unchanged) when the
// template has no placeholder: the caller then sends the prompt on stdin.
bool SubstitutePromptTemplateArg(const std::string& cmdUtf8, const std::string& promptUtf8, std::string& outUtf8);

} // namespace mortalsc
