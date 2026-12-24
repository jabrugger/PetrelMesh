#pragma once

// Every message is written in English, and that is how it goes to the log and to the databases. It is translated only
// when somebody is going to read it: messages.cpp has the Spanish text of each template. tests/check_messages.py checks
// that none is missing.

#include <concepts>
#include <string>
#include <string_view>
#include <vector>

namespace petrelmesh {

enum class Language { English, Spanish };

// "es", "en", or the language of the system for anything else ("auto").
Language language_from(const std::string& setting);
// The one that the file asks for, even if the rest of the file is wrong.
Language language_of_config(const std::string& path);
void set_language(Language lang);
Language current_language();

// Another language while it lives, for this thread only: each browser asks for its own.
class LanguageScope {
public:
    explicit LanguageScope(Language lang);
    ~LanguageScope();
    LanguageScope(const LanguageScope&) = delete;
    LanguageScope& operator=(const LanguageScope&) = delete;

private:
    int previous_;
};

inline std::string message_text(std::string_view s) { return std::string(s); }
template <std::integral T>
std::string message_text(T n) { return std::to_string(n); }

// Replaces each {} with the next value; {0}, {1}... name one of them.
std::string fill_message(std::string_view pattern, const std::vector<std::string>& values);
std::string_view translated_pattern(std::string_view english);

// The message in English.
template <class... A>
std::string msg(std::string_view english, const A&... values) {
    return fill_message(english, {message_text(values)...});
}

// The message in the current language.
template <class... A>
std::string tr(std::string_view english, const A&... values) {
    return fill_message(translated_pattern(english), {message_text(values)...});
}

// Translates a message that was already written. What is not a known message comes back as it is.
std::string localize(const std::string& english);

struct MessagePair {
    std::string_view english, spanish;
};
const std::vector<MessagePair>& all_messages();

} // namespace petrelmesh
