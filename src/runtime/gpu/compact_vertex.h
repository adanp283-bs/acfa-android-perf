#pragma once

#include <array>
#include <string>
#include <string_view>

// Specialize the straight-line vertex programs emitted by vp_glsl.cpp before
// driver compilation. Leave the interface, uniform indexing and ALU expressions
// intact. Return an empty string for any unsupported form.
inline std::string compactVertex(std::string_view s) {
  using namespace std::string_view_literals;
  constexpr auto inputs = "void main() {\n  vec4 v[16];\n"sv;
  constexpr auto buffers = "  vec4 o[16]; for(int j=0;j<16;++j) o[j]=vec4(0,0,0,1);\n"sv;
  constexpr auto operands = "  vec4 s0=vec4(0), s1=vec4(0), s2=vec4(0), vres=vec4(0), sres=vec4(0);\n"sv;
  constexpr auto exports = "  for(int j=0;j<15;++j) varyingOut[j]=o[j+1];\n"sv;
  const auto mainPos = s.find(inputs);
  const auto tempPos = s.find("  vec4 r[", mainPos);
  const auto outputPos = s.find(buffers, tempPos);
  const auto argsPos = s.find(operands, outputPos);
  const auto position = s.find("  vec4 p=o[0];", argsPos);
  const auto copyPos = s.find(exports, position);
  if (copyPos == s.npos || s.find("switch (pc)", argsPos) != s.npos) return {};

  // v[] is a read-only copy of the attributes. Only bypass it when each
  // assignment has the known identity mapping and the declared range is valid.
  std::array<bool,16> inputsUsed{}, outputsUsed{};
  std::array<bool,64> tempsUsed{};
  auto bindings = s.substr(mainPos + inputs.size(), tempPos - mainPos - inputs.size());
  for (size_t i = 0; i < inputsUsed.size(); ++i) {
    const auto index = std::to_string(i);
    const auto line = "  v[" + index + "] = attr" + index + ";\n";
    if (!bindings.starts_with(line)) continue;
    inputsUsed[i] = true;
    bindings.remove_prefix(line.size());
  }
  if (!bindings.empty()) return {};
  const auto temps = s.substr(tempPos, outputPos - tempPos);
  const auto closing = temps.find(']');
  if (closing == s.npos) return {};
  const std::string count(temps.substr(9, closing - 9));
  if (temps != "  vec4 r[" + count + "]; for(int i=0;i<" + count + ";++i) r[i] = vec4(0);\n") return {};

  // Each line is one RSX instruction. Its operand loads are pure and always
  // precede the corresponding ALU operations and masked writes. Verify that
  // no operand is read across instructions before dropping unused loads.
  std::string body;
  body.reserve(copyPos - argsPos);
  for (auto pos = argsPos + operands.size(); pos < position;) {
    const auto next = s.find('\n', pos);
    if (next >= position) return {};
    auto line = s.substr(pos, next + 1 - pos);
    for (auto name : {"s0"sv, "s1"sv, "s2"sv}) {
      const auto use = line.find(name);
      if (use == line.npos) continue;
      if (line.substr(use + name.size(), 3) != " = ") return {};
      const auto end = line.find("; ", use);
      if (end == line.npos) return {};
      if (line.find(name, end) == line.npos) {
        body += line.substr(0, use);
        line.remove_prefix(end + 2);
      }
    }
    body += line;
    pos = next + 1;
  }
  body += s.substr(position, copyPos - position);

  // Remove private register arrays, including the dynamically indexed output
  // copy. Keep vc[...] as-is: that is a UBO with real guest address arithmetic.
  std::string flat;
  flat.reserve(body.size());
  size_t begin = 0;
  for (size_t i = 0; i + 1 < body.size(); ++i) {
    const auto file = body[i];
    if ((file != 'r' && file != 'o' && file != 'v') || body[i+1] != '[') continue;
    size_t j = i + 2, n = 0;
    while (j < body.size() && body[j] >= '0' && body[j] <= '9') {
      n = n * 10 + size_t(body[j++] - '0');
      if (n >= 64) return {};
    }
    if (j == i + 2 || j == body.size() || body[j] != ']') return {};
    if (file == 'v' && (n >= inputsUsed.size() || !inputsUsed[n])) return {};
    if (file == 'o') {
      if (n >= outputsUsed.size()) return {};
      outputsUsed[n] = true;
    }
    if (file == 'r') tempsUsed[n] = true;
    flat.append(body, begin, i - begin);
    if (file == 'v') flat += "attr";
    else flat += file;
    flat += std::to_string(n);
    i = j;
    begin = j + 1;
  }
  flat.append(body, begin);

  std::string out(s.substr(0, mainPos));
  out += "void main() {\n";
  for (size_t i = 0; i < tempsUsed.size(); ++i)
    if (tempsUsed[i]) out += "  vec4 r" + std::to_string(i) + "=vec4(0);\n";
  for (size_t i = 0; i < outputsUsed.size(); ++i)
    if (outputsUsed[i]) out += "  vec4 o" + std::to_string(i) + "=vec4(0,0,0,1);\n";
  out += s.substr(outputPos + buffers.size(), argsPos + operands.size() - outputPos - buffers.size());
  out += flat;
  for (size_t i = 1; i < outputsUsed.size(); ++i) {
    out += "  varyingOut[" + std::to_string(i - 1) + "]=";
    out += outputsUsed[i] ? "o" + std::to_string(i) : "vec4(0,0,0,1)";
    out += ";\n";
  }
  out += s.substr(copyPos + exports.size());
  return out;
}
