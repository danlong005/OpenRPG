#pragma once
// rpgc -g: what a debugger front end needs to show a program's variables as
// RPG has them, written next to the program as <program>.rpgdbg (JSON).
//
// The DWARF debug information cannot say it: a PACKED(7:2) and a ZONED(5:0)
// are both a C++ double, a CHAR(10) and a VARCHAR(20) both a std::string.
// The OpenRPG VS Code extension reads this file to format values, name
// variables and translate RPG watch expressions.
//
// Format (version 1):
//   {
//     "version": 1,
//     "source": "/abs/path/PGM.rpgle",
//     "scopes": {
//       "":      { "AMT": FIELD, ... },   the program's own fields
//       "PROC":  { "X": FIELD, ... }      a procedure's parameters and locals
//     },
//     "structures": { "REC": { "qualified": true, "fields": { "QTY": FIELD } } }
//   }
//   FIELD: { "type": "PACKED", "length": 7, "digits": 7, "decimals": 2,
//            "dim": 3, "ds": "REC", "const": true, "parameter": true }
// with only the members that apply. Names are as the generated C++ spells
// them (uppercase). "ds" names the entry in "structures" that lays out a
// data structure, a LIKEDS one's included.
#include "ast.h"
#include <string>

namespace rpgc {

std::string debugInfoJson(rpg::Program& program, const std::string& source);

} // namespace rpgc
