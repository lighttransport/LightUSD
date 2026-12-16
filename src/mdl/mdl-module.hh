// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "types/value.hh"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace lightusd { namespace mdl {

constexpr size_t kMaxModuleBytes = 8 * 1024 * 1024;

struct Material {
  std::string name;
  std::map<std::string, std::string> parameter_types;
  std::map<std::string, Value> defaults;
  std::map<std::string, std::string> aliases;
  std::map<std::string, Value> overrides;
  bool omni_pbr = false;
};

struct Module {
  std::string version;
  std::vector<std::string> imports;
  std::map<std::string, Material> materials;
  bool incomplete = false;
};

inline bool Identifier(std::string_view token) {
  if (token.empty() || !(std::isalpha(static_cast<unsigned char>(token.front())) ||
                         token.front() == '_')) return false;
  for (char c : token) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
  }
  return true;
}

inline bool Number(std::string_view token, float* value) {
  const std::string text(token);
  char* end = nullptr;
  *value = std::strtof(text.c_str(), &end);
  return end != text.c_str() && std::isfinite(*value) &&
      (*end == '\0' || ((*end == 'f' || *end == 'F') && end[1] == '\0'));
}

inline bool Literal(const std::vector<std::string_view>& tokens, size_t begin,
                    size_t end, Value* value) {
  if (begin == end) return false;
  const auto token = tokens[begin];
  float values[3] = {};
  if (end == begin + 1) {
    if (Number(token, values)) *value = Value(values[0]);
    else if (token == "true" || token == "false") *value = Value(token == "true");
    else return false;
    return true;
  }
  if (tokens[begin + 1] != "(" || tokens[end - 1] != ")") return false;
  if (token == "texture_2d" && end == begin + 4) {
    const auto path = tokens[begin + 2];
    if (path.size() < 2 || path.front() != '"' || path.find('\\') != path.npos) return false;
    *value = Value::MakeAssetPath(std::string(path.substr(1, path.size() - 2)));
    return true;
  }
  if (token != "color" || !Number(tokens[begin + 2], values)) return false;
  if (end == begin + 4) values[1] = values[2] = values[0];
  else if (end != begin + 8 || tokens[begin + 3] != "," || tokens[begin + 5] != "," ||
           !Number(tokens[begin + 4], values + 1) || !Number(tokens[begin + 6], values + 2)) {
    return false;
  }
  *value = Value::MakeColor3f(values[0], values[1], values[2]);
  return true;
}

inline bool Parse(std::string_view text, Module* module) {
  if (!module || text.size() > kMaxModuleBytes) return false;
  std::vector<std::string_view> tokens;
  std::vector<char> delimiters;
  auto word = [](char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' ||
        c == '.' || c == '+' || c == '-';
  };
  for (size_t i = 0; i < text.size();) {
    const size_t start = i;
    const char c = text[i++];
    if (std::isspace(static_cast<unsigned char>(c))) continue;
    if (text.substr(start, 2) == "//") {
      i = text.find('\n', i);
      if (i == text.npos) break;
      continue;
    }
    if (text.substr(start, 2) == "/*") {
      i = text.find("*/", i + 1);
      if (i == text.npos) return false;
      i += 2;
      continue;
    }
    if (c == '"') {
      while (i < text.size() && text[i] != '"') i += text[i] == '\\' && i + 1 < text.size() ? 2 : 1;
      if (i == text.size()) return false;
      ++i;
    } else if (word(c)) {
      while (i < text.size() && word(text[i])) ++i;
    }
    if (c == '(' || c == '[' || c == '{') {
      if (delimiters.size() >= 64) return false;
      delimiters.push_back(c == '(' ? ')' : c == '[' ? ']' : '}');
    } else if (c == ')' || c == ']' || c == '}') {
      if (delimiters.empty() || delimiters.back() != c) return false;
      delimiters.pop_back();
    }
    if (tokens.size() >= 262144) return false;
    tokens.push_back(text.substr(start, i - start));
  }
  if (!delimiters.empty() || tokens.size() < 3 || tokens[0] != "mdl" || tokens[2] != ";") return false;
  float version = 0.0f;
  if (!Number(tokens[1], &version) || version < 1.0f) return false;
  Module result;
  result.version = std::string(tokens[1]);
  std::map<std::string, size_t> seen;
  auto arguments = [&](size_t* cursor, auto consume) {
    size_t begin = *cursor;
    size_t depth = 0;
    for (; *cursor < tokens.size(); ++*cursor) {
      const auto t = tokens[*cursor];
      if (depth == 0 && (t == "," || t == ")")) {
        if (begin != *cursor) consume(begin, *cursor);
        begin = *cursor + 1;
        if (t == ")") return true;
      } else if (t == "(" || t == "[") {
        if (++depth > 64) return false;
      } else if (t == ")" || t == "]") {
        if (!depth) return false;
        --depth;
      } else if (t == ";") return false;
    }
    return false;
  };
  for (size_t i = 3; i < tokens.size(); ++i) {
    if (tokens[i] == "import") {
      std::string name;
      while (++i < tokens.size() && tokens[i] != ";") name += tokens[i];
      if (i == tokens.size()) return false;
      if (!name.empty()) result.imports.push_back(std::move(name));
      continue;
    }
    if (i + 3 >= tokens.size() || tokens[i] != "export" || tokens[i + 1] != "material" ||
        !Identifier(tokens[i + 2]) || tokens[i + 3] != "(") continue;
    Material material;
    material.name = std::string(tokens[i + 2]);
    i += 4;
    if (!arguments(&i, [&](size_t first, size_t last) {
      if (tokens[first] == "uniform" || tokens[first] == "varying") ++first;
      if (last - first < 2 || !Identifier(tokens[first]) ||
          !Identifier(tokens[first + 1])) {
        result.incomplete = true;
        return;
      }
      const std::string name(tokens[first + 1]);
      material.parameter_types.emplace(name, std::string(tokens[first]));
      const size_t equals = first + 2;
      if (equals < last && tokens[equals] == "=") {
        Value value;
        if (Literal(tokens, equals + 1, last, &value))
          material.defaults.emplace(name, std::move(value));
        else result.incomplete = true;
      }
    })) return false;
    if (i + 1 < tokens.size() && tokens[i + 1] == "=") {
      size_t body = i + 2;
      while (body < tokens.size() && (Identifier(tokens[body]) || tokens[body] == ":")) ++body;
      if (body > i + 2 && body < tokens.size() && tokens[body] == "(" &&
          tokens[body - 1] == "OmniPBR") {
        ++body;
        if (!arguments(&body, [&](size_t first, size_t last) {
          if (last < first + 3 || !Identifier(tokens[first]) || tokens[first + 1] != ":") {
            result.incomplete = true;
            return;
          }
          const std::string key(tokens[first]);
          Value value;
          if (Literal(tokens, first + 2, last, &value)) material.overrides.emplace(key, std::move(value));
          else if (last == first + 3 && Identifier(tokens[first + 2]))
            material.aliases.emplace(key, std::string(tokens[first + 2]));
          else result.incomplete = true;
        })) return false;
        material.omni_pbr = body + 1 < tokens.size() && tokens[body + 1] == ";";
        i = body;
      }
    }
    const std::string name = material.name;
    if (++seen[name] == 1) result.materials.emplace(name, std::move(material));
    else {
      result.materials.erase(name);
      result.incomplete = true;
    }
  }
  *module = std::move(result);
  return true;
}

}}  // namespace lightusd::mdl
