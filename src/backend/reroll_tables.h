// What the loops of a circuit of repeated components read (reroll.h): the components in tiles, where every class finds its
// inputs and leaves its results, and the sums that make the module's rows and matrix entries of them. Start at make().
#pragma once
#include <span>
#include <string>
#include <vector>

#include "../../runtime/vams_model.h"
#include "reroll.h"

namespace vams::be {

// ToCardR, ToCardQ: JR and JQ again, for the entries that the card and the temperature decide. They stand in the cache:
// the set-up adds them up, an evaluation copies them.
enum Target : uint32_t { ToRes, ToChg, ToJr, ToJq, ToCardR, ToCardQ, kTargets };
constexpr uint32_t kLongestRun = 8;       // terms of a sum that is written out; a longer one is a loop
constexpr uint32_t kNegative = 1u << 31;  // of a term's position; of a row: it goes on from an earlier tile
constexpr uint32_t kFromZero = 1u << 30;  // of a row: Group::fromZero

// Rows whose sums look alike: as many terms, of the same signs.
struct Group {
  Target target;
  bool goesOn;            // adds to what an earlier tile left in the row
  bool fromZero;          // 0 plus the first term, not the first term (-0 becomes 0)
  uint32_t terms, signs;  // bit k: term k is subtracted
  // The rows are taken a vector at a time. Column 0 is the row, column k + 1 the position of
  // term k. `slices`: the columns that are consecutive numbers in every vector.
  uint32_t slices;
  std::vector<uint32_t> range;  // per tile, its first vector and its end
  std::vector<uint32_t> index;  // per vector and column: the first number of a slice, or all of them
  uint32_t words = 0;           // of `index`, per vector
};
struct LongRows {  // the others, one after the other
  std::vector<uint32_t> range, row, begin, terms;
};

// What each tile holds of each class.
enum Field : uint32_t {
  Count,
  Inputs,
  Card,
  Cache,
  Res,
  Chg,
  Jr,
  Jq,
  CardFrom,
  TableFrom,
  Memory,
  MemoryFrom,
  Whole,
  Own,
  kFields
};  // Count: with those that fill the last vector; Whole: the components in full vectors; Own: all

class RollTables {
 public:
  RollTables(Unit& unit, const RollInput& in, const RollTarget& to, const RollPlan& p, const StringInterner& texts,
             const std::string& kernelName);
  bool make();  // false: the circuit stays straight-line code

 protected:
  static constexpr uint32_t kTile = 4096;  // numbers of results of a tile: they fit the first-level cache
  struct Term {
    uint32_t row, component, at;  // at: the class's result (a row it writes, or an entry)
    bool negative;
  };

  uint32_t entryOf(uint32_t row, uint32_t col) const;  // of the module's matrix, or kNone32
  uint32_t placeOf(Target t, uint32_t row) const {     // of a row of a target, in the array it goes to
    return t == ToJr && !target.place.empty() ? target.place[row] : row;
  }
  // Unknown j of class c, for its component i: an unknown of the module. The nets that stand for contributions are read
  // by nothing: kNone32.
  uint32_t unknown(uint32_t c, uint32_t i, uint32_t j) const;
  bool unread(uint32_t c, uint32_t j) const;  // the flow of a source of potential only: nothing in the class reads it
  // A class has `rows` nodes; what it computes begins at row `inputs`.
  uint32_t rows(uint32_t c) const { return kernels[c].rows - plan.classes[c].inputs; }
  uint32_t padded(uint32_t n) const { return (n + W - 1) / W * W; }
  uint32_t& f(uint32_t t, uint32_t c, Field k) { return layout[(size_t(t) * C + c) * kFields + k]; }
  // A sum starts from 0, as in every kernel, but for the rows that are equations.
  bool fromZero(uint32_t t, uint32_t r) const { return (t <= ToChg ? r : target.entries[r].row) < target.nets; }
  bool hasCards(int q) const { return std::ranges::contains(carded[q], 1); }

  Unit& x;
  const RollInput& input;
  const AmirModule& m;
  const RollTarget& target;
  const RollPlan& plan;
  const StringInterner& strings;
  const std::string& name;
  const unsigned W;               // lanes of a vector
  const uint32_t C, comps, E, F;  // classes, components, entries of the matrix, flows that are unknowns
  const uint32_t rowsOf[kTargets];
  std::vector<ClassKernels> kernels, evaluated;  // evaluated: what an evaluation calls (leaveCardEntriesToTheSetup)
  std::vector<uint8_t> modes;                    // per flow: vams_env.flow_mode

  uint32_t tiles = 0;
  std::vector<uint32_t> layout;  // [tile][class][Field]
  std::vector<uint32_t> inputsFrom{0}, inputIndex, slicesFrom{0}, inputSlices, cardIndex, memoryIndex, cacheFrom{0};
  std::vector<double> constants;
  std::vector<std::vector<uint8_t>> adjacent;  // per class and variable: its cells are neighbours in every full vector
  std::vector<uint8_t> written;                // per cell of the state: some class stores it
  uint32_t numCache = 0, mostInputs = 0, mostOut = 0, mostMemory = 0, mostCache = 0, flowsAt = 0;

  std::vector<uint8_t> carded[2];  // per entry of JR, of JQ: it stands in the cache
  // From the cache into JR or JQ: (first entry, end) of whole vectors, (first entry, which of the W) of those that have
  // some, then one by one.
  std::vector<uint32_t> copies[2][3];
  std::vector<Group> groups;
  std::vector<LongRows> longRows = std::vector<LongRows>(kTargets);  // per target

 private:
  bool numberTheImplicit();
  void cut(uint32_t limit);
  void entryTerm(Target to, uint32_t row, uint32_t col, uint32_t comp, size_t at, bool negative);
  void termsOfTheNets();
  void termsOfTheEquations();
  void chooseCardEntries();
  void termsOfTheFlows();
  void leaveCardEntriesToTheSetup();
  bool sortTerms();
  struct TileUse {
    std::vector<uint32_t> inputs;  // the unknowns, a lane each
    uint32_t results = 0, cells = 0;
  };
  bool layOutTiles();
  void layOutClass(uint32_t t, uint32_t c, const std::vector<uint32_t>& own, TileUse& use);
  void listInputs(const std::vector<uint32_t>& inputs);

  // The terms of one row in one tile.
  struct Piece {
    uint32_t key, tile, row, first, count;  // pieces of one key look alike (keyOf); first: of `terms`
    static uint32_t keyOf(Target to, bool goesOn, bool fromZero, uint32_t count, uint32_t signs);
    Target to() const { return static_cast<Target>(key >> 14); }
    bool goesOn() const { return key >> 13 & 1; }
    bool fromZero() const { return key >> 12 & 1; }
    uint32_t signs() const { return key & 255; }
  };
  // Rows that look alike, W to a vector.
  struct RowVectors {
    struct One {
      uint32_t tile, slices;  // slices: as Group::slices
      size_t first;           // in `lanes`
    };
    std::vector<One> list;
    std::vector<uint32_t> lanes;  // [vector][column][lane]
    uint32_t columns = 0;
  };
  void makeSums();
  void cutRow(Target t, uint32_t r, std::vector<Piece>& pieces) const;
  bool isRead(Target t, uint32_t r) const;
  uint32_t position(Target t, const Term& q);
  uint32_t number(const Piece& p, uint32_t c);
  void groupInVectors(std::span<const Piece> alike);
  void addVector(RowVectors& v, std::span<const Piece> rows);
  void addGroup(const RowVectors& v, const Piece& shape, uint32_t common, bool having);
  void listLongRows(Target t, std::span<const Piece> pieces);
  void findModes();
  void listCardCopies();

  std::vector<uint32_t> implicitOf;       // per state of the module: its number among the implicit unknowns
  std::vector<uint32_t> outSlots, react;  // per class: numbers of results of a component; whether it has charges
  std::vector<uint32_t> tileOf, lane;     // per component; lane: its place among its class's in the tile
  std::vector<Term> terms[kTargets];
  std::vector<uint32_t> rowBegin[kTargets];  // per row its first term
  bool complete = true;                      // every entry of a class is one of the module's
};

}  // namespace vams::be
