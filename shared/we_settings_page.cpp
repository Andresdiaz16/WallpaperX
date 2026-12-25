// SPDX-License-Identifier: GPL-3.0-or-later

#include "we_settings_page.h"

#include "property_rules.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <ranges>

namespace wallpaperx::we {

namespace {

using manifest::Value;

bool isNameStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

bool isNamePart(char c) {
    return isNameStart(c) || (c >= '0' && c <= '9');
}

bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

// JavaScript's Number(text) for decimal text: blank is 0, anything else not wholly a decimal number NaN.
double numberFrom(std::string_view text) {
    while (!text.empty() && isSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && isSpace(text.back())) text.remove_suffix(1);
    if (text.empty()) return 0.0;
    // from_chars also reads "inf" and "nan", which JavaScript spells otherwise.
    const std::size_t first = text.front() == '-' ? 1 : 0;
    if (first >= text.size() || !(isDigit(text[first]) || text[first] == '.')) return std::numeric_limits<double>::quiet_NaN();
    double number = 0.0;
    const auto [past, error] = std::from_chars(text.data(), text.data() + text.size(), number);
    return error == std::errc{} && past == text.data() + text.size() ? number : std::numeric_limits<double>::quiet_NaN();
}

bool truthy(const Value& value) {
    if (const bool* flag = std::get_if<bool>(&value)) return *flag;
    if (const double* number = std::get_if<double>(&value)) return *number != 0.0 && !std::isnan(*number);
    return !std::get<std::string>(value).empty();
}

// JavaScript's == over the three kinds of value.
bool looselyEqual(const Value& a, const Value& b) {
    if (const bool* flag = std::get_if<bool>(&a); flag && !std::holds_alternative<bool>(b)) return looselyEqual(*flag ? 1.0 : 0.0, b);
    if (const bool* flag = std::get_if<bool>(&b); flag && !std::holds_alternative<bool>(a)) return looselyEqual(a, *flag ? 1.0 : 0.0);
    if (a.index() == b.index()) return a == b;
    const std::string* text = std::get_if<std::string>(&a);
    return numberFrom(text ? *text : std::get<std::string>(b)) == std::get<double>(text ? b : a);
}

} // namespace

class Condition::Parser {
public:
    explicit Parser(std::string_view text) : m_text(text) {}

    std::optional<std::vector<Node>> parse() {
        skipSpace();
        if (m_at == m_text.size()) return std::vector<Node>{};
        const std::optional<std::size_t> root = parseOr(0);
        skipSpace();
        if (!root || m_at != m_text.size()) return std::nullopt;
        return std::move(m_nodes);
    }

private:
    // Far past the three operators and one '!' the items write. Bounds the recursion of parsing and of
    // evaluating alike.
    static constexpr int kMaxDepth = 32;
    static constexpr std::size_t kMaxNodes = 256;

    void skipSpace() {
        while (m_at < m_text.size() && isSpace(m_text[m_at])) ++m_at;
    }

    bool take(std::string_view token) {
        skipSpace();
        if (!m_text.substr(m_at).starts_with(token)) return false;
        m_at += token.size();
        return true;
    }

    std::optional<std::size_t> add(Node node) {
        if (m_nodes.size() >= kMaxNodes) return std::nullopt;
        m_nodes.push_back(std::move(node));
        return m_nodes.size() - 1;
    }

    std::optional<std::size_t> pair(Node::Kind kind, std::size_t left, std::size_t right) {
        Node node;
        node.kind = kind;
        node.left = left;
        node.right = right;
        return add(std::move(node));
    }

    std::optional<std::size_t> parseOr(int depth) {
        std::optional<std::size_t> left = parseAnd(depth);
        while (left && take("||")) {
            const std::optional<std::size_t> right = parseAnd(depth);
            left = right ? pair(Node::Kind::Or, *left, *right) : std::nullopt;
        }
        return left;
    }

    std::optional<std::size_t> parseAnd(int depth) {
        std::optional<std::size_t> left = parseCompare(depth);
        while (left && take("&&")) {
            const std::optional<std::size_t> right = parseCompare(depth);
            left = right ? pair(Node::Kind::And, *left, *right) : std::nullopt;
        }
        return left;
    }

    std::optional<std::size_t> parseCompare(int depth) {
        const std::optional<std::size_t> left = parseUnary(depth);
        if (!left) return std::nullopt;
        const Node::Kind kind = take("==") ? Node::Kind::Equal : take("!=") ? Node::Kind::NotEqual : Node::Kind::Literal;
        if (kind == Node::Kind::Literal) return left;
        const std::optional<std::size_t> right = parseUnary(depth);
        return right ? pair(kind, *left, *right) : std::nullopt;
    }

    std::optional<std::size_t> parseUnary(int depth) {
        if (depth > kMaxDepth) return std::nullopt;
        skipSpace();
        if (m_at == m_text.size()) return std::nullopt;
        const char c = m_text[m_at];
        if (c == '!') {
            ++m_at;
            const std::optional<std::size_t> operand = parseUnary(depth + 1);
            return operand ? pair(Node::Kind::Not, *operand, 0) : std::nullopt;
        }
        if (c == '(') {
            ++m_at;
            const std::optional<std::size_t> inner = parseOr(depth + 1);
            return inner && take(")") ? inner : std::nullopt;
        }
        if (c == '\'') {
            const std::size_t end = m_text.find('\'', m_at + 1);
            if (end == std::string_view::npos) return std::nullopt;
            Node node;
            node.literal = std::string(m_text.substr(m_at + 1, end - m_at - 1));
            m_at = end + 1;
            return add(std::move(node));
        }
        if (isDigit(c) || c == '-') return parseNumber();
        if (isNameStart(c)) return parseName();
        return std::nullopt;
    }

    std::optional<std::size_t> parseNumber() {
        const std::size_t start = m_at;
        if (m_text[m_at] == '-') ++m_at;
        const auto digits = [this] {
            const std::size_t from = m_at;
            while (m_at < m_text.size() && isDigit(m_text[m_at])) ++m_at;
            return m_at > from;
        };
        if (!digits()) return std::nullopt;
        if (m_at < m_text.size() && m_text[m_at] == '.') {
            ++m_at;
            if (!digits()) return std::nullopt;
        }
        if (m_at < m_text.size() && isNamePart(m_text[m_at])) return std::nullopt;
        double number = 0.0;
        const auto [past, error] = std::from_chars(m_text.data() + start, m_text.data() + m_at, number);
        if (error != std::errc{} || past != m_text.data() + m_at) return std::nullopt;
        Node node;
        node.literal = number;
        return add(std::move(node));
    }

    std::optional<std::size_t> parseName() {
        const std::size_t start = m_at;
        while (m_at < m_text.size() && isNamePart(m_text[m_at])) ++m_at;
        const std::string_view name = m_text.substr(start, m_at - start);
        Node node;
        if ((name == "true" || name == "false") && !m_text.substr(m_at).starts_with('.')) {
            node.literal = name == "true";
            return add(std::move(node));
        }
        constexpr std::string_view kValue = ".value";
        if (!m_text.substr(m_at).starts_with(kValue)) return std::nullopt;
        m_at += kValue.size();
        if (m_at < m_text.size() && isNamePart(m_text[m_at])) return std::nullopt;
        node.kind = Node::Kind::Name;
        node.name = std::string(name);
        return add(std::move(node));
    }

    std::string_view m_text;
    std::size_t m_at = 0;
    std::vector<Node> m_nodes;
};

std::optional<Condition> Condition::parse(std::string_view text) {
    auto nodes = Parser(text).parse();
    if (!nodes) return std::nullopt;
    Condition condition;
    condition.m_nodes = std::move(*nodes);
    return condition;
}

std::vector<std::string> Condition::names() const {
    std::vector<std::string> out;
    for (const Node& node : m_nodes) {
        if (node.kind == Node::Kind::Name) out.push_back(node.name);
    }
    return out;
}

std::vector<std::string> Condition::comparedNames() const {
    std::vector<std::string> out;
    for (const Node& node : m_nodes) {
        if (node.kind != Node::Kind::Equal && node.kind != Node::Kind::NotEqual) continue;
        for (const std::size_t operand : {node.left, node.right}) {
            if (m_nodes[operand].kind == Node::Kind::Name) out.push_back(m_nodes[operand].name);
        }
    }
    return out;
}

std::optional<Value> Condition::evaluate(std::size_t at, const Lookup& valueOf) const {
    const Node& node = m_nodes[at];
    using enum Node::Kind;
    switch (node.kind) {
    case Name:
        return valueOf(node.name);
    case Literal:
        return node.literal;
    case Not: {
        const std::optional<Value> operand = evaluate(node.left, valueOf);
        return operand ? std::optional<Value>(!truthy(*operand)) : std::nullopt;
    }
    case Equal:
    case NotEqual:
    case And:
    case Or: {
        // Both sides, never cut short, so a name with no value is always found.
        const std::optional<Value> left = evaluate(node.left, valueOf);
        const std::optional<Value> right = evaluate(node.right, valueOf);
        if (!left || !right) return std::nullopt;
        if (node.kind == And) return truthy(*left) && truthy(*right);
        if (node.kind == Or) return truthy(*left) || truthy(*right);
        return looselyEqual(*left, *right) == (node.kind == Equal);
    }
    }
    return std::nullopt;
}

std::optional<bool> Condition::holds(const Lookup& valueOf) const {
    if (m_nodes.empty()) return true;
    const std::optional<Value> value = evaluate(m_nodes.size() - 1, valueOf);
    return value ? std::optional<bool>(truthy(*value)) : std::nullopt;
}

ConditionJudge::ConditionJudge(const Project& project) {
    for (const Setting& setting : project.settings) {
        if (!std::holds_alternative<std::monostate>(setting.value)) m_valued.insert(setting.name);
        if (setting.type == Setting::Type::Color) m_colours.insert(setting.name);
    }
}

std::optional<Condition> ConditionJudge::of(const Setting& setting) const {
    auto condition = Condition::parse(setting.condition);
    const auto in = [](const std::set<std::string_view>& names) { return [&names](const std::string& name) { return names.contains(name); }; };
    if (!condition || !std::ranges::all_of(condition->names(), in(m_valued)) || std::ranges::any_of(condition->comparedNames(), in(m_colours))) {
        return std::nullopt;
    }
    return condition;
}

SettingsPage settingsPage(const Project& project, const std::vector<manifest::Property>& offered) {
    SettingsPage page;
    for (const Setting& setting : project.settings) {
        if (std::optional<Value> value = ownValue(setting)) page.ownValues.emplace_back(setting.name, std::move(*value));
    }
    page.declaresSettings = !project.settingProblems.empty() || std::ranges::any_of(project.settings, [](const Setting& s) {
        return we::holdsValue(s.type) && s.name != kAccentColour;
    });
    page.settingsLeftOut = settingsLeftOut(project.unmet);
    const ConditionJudge judge(project);
    std::optional<std::size_t> group;
    for (const Setting& setting : project.settings) {
        PageEntry entry;
        switch (setting.type) {
        case Setting::Type::Group: {
            entry.kind = PageEntry::Kind::Group;
            std::string heading = plainLabel(setting.text);
            if (heading.empty() && showsAsWritten(setting.name)) heading = setting.name;
            if (!heading.empty()) entry.lines.push_back({LabelLine::Kind::Text, std::move(heading), true});
            break;
        }
        case Setting::Type::Text:
        case Setting::Type::Label:
            entry.kind = PageEntry::Kind::Label;
            entry.lines = noteLines(setting.text);
            if (entry.lines.empty()) continue;
            break;
        default: {
            entry.key = std::string(kSceneSettingPrefix) + setting.name;
            const bool shown = std::ranges::contains(offered, entry.key, &manifest::Property::key);
            const bool listed = std::ranges::contains(page.entries, entry.key, &PageEntry::key);
            if (!shown || listed) continue;
            if (setting.type == Setting::Type::Slider && setting.precision) {
                entry.decimals = std::min(*setting.precision, kMaxShownDecimals);
            }
            break;
        }
        }
        if (auto condition = judge.of(setting)) entry.condition = std::move(*condition);
        if (entry.kind != PageEntry::Kind::Group) entry.group = group;
        page.entries.push_back(std::move(entry));
        if (page.entries.back().kind == PageEntry::Kind::Group) group = page.entries.size() - 1;
    }
    return page;
}

std::vector<bool> shownEntries(const SettingsPage& page, const CurrentValue& current) {
    const Condition::Lookup valueOf = [&](std::string_view name) -> std::optional<Value> {
        if (std::optional<Value> value = current(std::string(kSceneSettingPrefix) + std::string(name))) return value;
        const auto own = std::ranges::find(page.ownValues, name, &std::pair<std::string, Value>::first);
        return own == page.ownValues.end() ? std::nullopt : std::optional<Value>(own->second);
    };
    std::vector<bool> shown(page.entries.size());
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        const PageEntry& entry = page.entries[i];
        const bool inShownGroup = !entry.group || *entry.group >= i || shown[*entry.group];
        shown[i] = inShownGroup && entry.condition.holds(valueOf).value_or(true);
    }
    return shown;
}

} // namespace wallpaperx::we
