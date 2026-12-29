// A SPICE netlist (LRM Annex E) read into its cards, and SPICE's spellings of names, numbers and expressions in
// Verilog-AMS. Private to src/hier/; spice.cpp makes modules of it.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vams::hier {

std::string lower(std::string_view s);
std::string upper(std::string_view s);
// A Verilog-AMS spelling of a SPICE name: plain if it is an identifier, else escaped.
std::string ident(std::string_view name);
// A SPICE number: digits with an optional scale factor and trailing unit letters
// (1K, 10MEG, 3PF, 0.3NS, 1E-18). False when it is not a number.
bool spiceNumber(std::string_view text, double& out);
// A SPICE expression in Verilog-AMS. `access` writes V(...) and I(...); without it (a parameter's
// value) they are errors. `error` names what cannot be written.
using Access = std::function<std::string(bool potential, const std::vector<std::string>& args)>;
std::string expression(std::string_view text, const Access& access, std::string& error);
// A parameter value of a card: a number, or `{expression}` in the subcircuit's parameters.
std::string value(std::string_view text);

using NamedValues = std::vector<std::pair<std::string, std::string>>;  // lower-case names, Verilog-AMS values

struct Card {
  std::vector<std::string> words;  // `a=b` stays one word; parentheses split as words
  uint32_t line = 0;
  std::string text;  // the whole card, for the ones that hold an expression
};

struct Netlist {
  struct Subckt {
    std::string name;
    std::vector<std::string> ports;
    NamedValues params, locals;  // .SUBCKT's, .PARAM's
    std::vector<Card> cards;
    uint32_t line = 0;
  };
  struct Model {
    std::string name, type;
    NamedValues params;  // lower-case names, Verilog values
    uint32_t line = 0;
  };
  std::vector<Subckt> subckts;
  std::vector<Model> models;
  std::vector<std::string> hdlFiles;
  NamedValues globals;  // .PARAM outside a subcircuit
  std::vector<std::string> errors, warnings;
};

// The netlist of the `//! spice` lines of a source, and of the files they include relative to `dir`.
Netlist readNetlist(std::string_view source, std::string dir);

}  // namespace vams::hier
