// The Verilog-AMS module of a SPICE subcircuit (LRM Annex E). Private to src/hier/.
#pragma once
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "spice_netlist.h"
#include "vams/driver/compilation.h"

namespace vams::hier {

// The primitives of stdlib/spice_primitives.vams that have a name of Table E.1.
bool isSpicePrimitive(std::string_view name);

class SubcktWriter {
 public:
  // `models`: the model cards of the netlist; `uic`: something gives a capacitor or an inductor its initial condition;
  // `primitives` gets the primitives the cards use.
  SubcktWriter(Compilation& comp, const Netlist& net, const Netlist::Subckt& s, const std::set<std::string>& models,
               bool uic, std::set<std::string>& primitives)
      : c(comp),
        net_(net),
        s_(s),
        models_(models),
        uic_(uic),
        primitives_(primitives),
        nodes_(s.ports.begin(), s.ports.end()) {}
  std::string text();

 private:
  // A card in its parts: the words after its name, and its `name=value`s.
  struct Parts {
    const Card& card;
    std::string name;
    std::vector<std::string> words;
    NamedValues named;
  };
  void card(const Card& card);
  void passive(const Parts& p);               // R C L
  void source(const Parts& p, bool voltage);  // V I
  void line(const Parts& p);                  // T
  void behaviouralSource(const Parts& p);     // B
  void voltageControlled(const Parts& p);     // E G
  void currentControlled(const Parts& p);     // F H
  void semiconductor(const Parts& p);         // D Q M J Z
  void subcircuit(const Parts& p);            // X
  std::string coupledInductors();             // K, with the inductors it names
  void instance(const Parts& p, const std::string& module, std::span<const std::string> ports,
                const std::string& overrides);
  void contribution(const Parts& p, bool potential, const std::string& expr);
  std::string node(const std::string& name);
  void need(const std::string& primitive) { primitives_.insert(primitive); }
  void refuse(const Card& card, const std::string& why);

  Compilation& c;
  const Netlist& net_;
  const Netlist::Subckt& s_;
  const std::set<std::string>& models_;
  const bool uic_;
  std::set<std::string>& primitives_;
  std::set<std::string> nodes_, voltageSources_, coupled_;  // lower-case names
  bool ground_ = false;
  std::string body_;
};

}  // namespace vams::hier
