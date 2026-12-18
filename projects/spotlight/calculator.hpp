#pragma once

#include <glib.h>

#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>

class Calculator {
public:
    static std::string evaluate(const std::string& query) {
        const bool explicit_request = !query.empty() && query.front() == '=';
        std::string expression = explicit_request ? query.substr(1) : query;
        if (expression.empty() || g_utf8_strlen(expression.c_str(), -1) > 100)
            return {};
        for (const auto& [from, to] : {std::pair{"×", "*"}, {"÷", "/"}, {"−", "-"}}) {
            for (std::size_t pos = 0; (pos = expression.find(from, pos)) != std::string::npos;)
                expression.replace(pos++, std::char_traits<char>::length(from), to);
        }
        try {
            Calculator parser(expression.c_str());
            const auto result = parser.sum();
            if (*parser.cursor_ || (!explicit_request && !result.binary))
                return {};
            char buffer[G_ASCII_DTOSTR_BUF_SIZE];
            return g_ascii_formatd(buffer, sizeof buffer, "%.12g", result.value);
        } catch (const std::invalid_argument&) {
            return {};
        }
    }

private:
    struct Value {
        double value;
        bool binary = false;
    };

    explicit Calculator(const char* expression) : cursor_(expression) {}
    const char* cursor_;

    char peek() {
        while (g_ascii_isspace(*cursor_))
            ++cursor_;
        return *cursor_;
    }

    bool consume(char token) {
        if (peek() != token)
            return false;
        ++cursor_;
        return true;
    }

    static double checked(double value) {
        if (!std::isfinite(value) || std::abs(value) > 1e100)
            throw std::invalid_argument("out of range");
        return value;
    }

    Value sum() {
        auto left = product();
        while (peek() == '+' || peek() == '-') {
            const char op = *cursor_++;
            const auto right = product().value;
            left = {checked(op == '+' ? left.value + right : left.value - right), true};
        }
        return left;
    }

    Value product() {
        auto left = signed_value();
        while (peek() == '*' || peek() == '/' || peek() == '%') {
            const char op = *cursor_++;
            const auto right = signed_value().value;
            if (op == '*') {
                left = {checked(left.value * right), true};
            } else if (op == '/') {
                left = {checked(left.value / right), true};
            } else {
                double remainder = std::fmod(left.value, right);
                if (remainder && std::signbit(remainder) != std::signbit(right))
                    remainder += right;
                left = {checked(std::copysign(std::abs(remainder), right)), true};
            }
        }
        return left;
    }

    Value signed_value() {
        if (consume('+'))
            return {signed_value().value};
        if (consume('-'))
            return {-signed_value().value};
        auto base = atom();
        if (!consume('^')) {
            if (peek() != '*' || cursor_[1] != '*')
                return base;
            cursor_ += 2;
        }
        const double exponent = signed_value().value;
        if (std::abs(exponent) > 100)
            throw std::invalid_argument("exponent out of range");
        return {checked(std::pow(base.value, exponent)), true};
    }

    Value atom() {
        if (consume('(')) {
            const auto value = sum();
            if (!consume(')'))
                throw std::invalid_argument("missing parenthesis");
            return value;
        }
        if (!g_ascii_isdigit(peek()) && peek() != '.')
            throw std::invalid_argument("expected number");
        const char* start = cursor_;
        const bool hex = start[0] == '0' && (start[1] == 'x' || start[1] == 'X');
        const bool binary = start[0] == '0' && (start[1] == 'b' || start[1] == 'B');
        const bool octal = start[0] == '0' && (start[1] == 'o' || start[1] == 'O');
        if (hex || binary || octal) {
            const int radix = hex ? 16 : binary ? 2 : 8;
            cursor_ += 2;
            if (*cursor_ == '_')
                ++cursor_;
            double value = 0;
            bool has_digit = false;
            while (true) {
                const int digit = g_ascii_xdigit_value(*cursor_);
                if (digit < 0 || digit >= radix)
                    break;
                has_digit = true;
                value = checked(value * radix + digit);
                ++cursor_;
                if (*cursor_ == '_') {
                    ++cursor_;
                    const int next = g_ascii_xdigit_value(*cursor_);
                    if (next < 0 || next >= radix)
                        throw std::invalid_argument("invalid digit separator");
                }
            }
            if (!has_digit)
                throw std::invalid_argument("expected digit");
            return {value};
        }
        std::string number;
        digits(number);
        if (*cursor_ == '.') {
            number += *cursor_++;
            digits(number);
        }
        if (*cursor_ == 'e' || *cursor_ == 'E') {
            number += *cursor_++;
            if (*cursor_ == '+' || *cursor_ == '-')
                number += *cursor_++;
            digits(number);
        }
        char* end = nullptr;
        const double value = g_ascii_strtod(number.c_str(), &end);
        if (end == number.c_str() || *end ||
            (number.size() > 1 && number.front() == '0' &&
             number.find_first_of(".eE") == std::string::npos && value != 0))
            throw std::invalid_argument("invalid number");
        return {checked(value)};
    }

    void digits(std::string& number) {
        while (g_ascii_isdigit(*cursor_)) {
            number += *cursor_++;
            if (*cursor_ == '_') {
                ++cursor_;
                if (!g_ascii_isdigit(*cursor_))
                    throw std::invalid_argument("invalid digit separator");
            }
        }
    }
};
