#ifndef CODEGEN_H
#define CODEGEN_H

#include "ast.h"
#include "extdesc.h"
#include "sql_utils.h"
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace rpg {

// DSPF field descriptor (loaded from .dspfd at compile time)
struct DspfFldInfo {
    std::string name;
    std::string alias; // ALIAS(name) keyword — RPG-visible variable name,
                        // if different from the DDS field name itself
    std::string dftval; // DFTVAL('text') keyword — the flat RPG variable's
                         // initial value (quotes already stripped)
    char  dtype = 'A'; // A=char, S=zoned, P=packed, B=binary, F=float
    int   len   = 1;
    int   dec   = 0;
    char  io    = 'O'; // I=input, O=output, B=both, H=hidden
    // RPG-visible variable name: the alias if the field has one, else its
    // own DDS name. The generated _buf struct member is always the DDS
    // name, regardless — only how RPG source refers to the field changes.
    const std::string& rpgName() const { return alias.empty() ? name : alias; }
};

struct DspfRecInfo {
    std::string name;
    std::vector<DspfFldInfo> fields;
};

struct DspfFileInfo {
    std::string filename;
    std::vector<DspfRecInfo> records;
    // record name → index for fast lookup
    std::map<std::string, size_t> recIdx;
};

class CodeGen : public ASTVisitor {
public:
    std::string generate(Program& program);
    // Replaces each emitGeneratedLine() marker in generated code with
    // "#line N \"cppPath\"", N being the line after it in that file.
    static std::string resolveLineMarkers(const std::string& code, const std::string& cppPath);
    void setDebugMode(bool on, const std::string& src_file) {
        debug_mode_ = on;
        source_file_ = src_file;
    }
    void setExtFileDescs(std::map<std::string, ExternalFileDesc> descs) {
        ext_file_descs_ = std::move(descs);
    }
    void setDspfDescs(std::map<std::string, DspfFileInfo> descs) {
        dspf_descs_ = std::move(descs);
    }
    void setConfDsn(std::string dsn) { conf_dsn_ = std::move(dsn); }
    // rpgc -shared: the program is a shared library others call, exporting
    // a C function of this name instead of having a main().
    void setSharedProgram(std::string name) { shared_program_ = std::move(name); }
    // Whether the program calls other programs (EXTPGM, CALL), which are
    // loaded at run time.
    bool usesProgramCalls() const { return uses_pgm_calls_; }

    void visit(Identifier& node) override;
    void visit(IntLiteral& node) override;
    void visit(FloatLiteral& node) override;
    void visit(StringLiteral& node) override;
    void visit(BinaryExpr& node) override;
    void visit(NotExpr& node) override;
    void visit(BIFCall& node) override;
    void visit(FuncCall& node) override;
    void visit(DclF& node) override;
    void visit(IRecordFormat& node) override;
    void visit(ORecordFormat& node) override;
    void visit(DclC& node) override;
    void visit(DclS& node) override;
    void visit(EvalStmt& node) override;
    void visit(DsplyStmt& node) override;
    void visit(ReturnStmt& node) override;
    void visit(IfStmt& node) override;
    void visit(DowStmt& node) override;
    void visit(DouStmt& node) override;
    void visit(ForStmt& node) override;
    void visit(SelectStmt& node) override;
    void visit(IterStmt& node) override;
    void visit(LeaveStmt& node) override;
    void visit(DclPR& node) override;
    void visit(DclProc& node) override;
    void visit(ExprStmt& node) override;
    void visit(DclDS& node) override;
    void visit(DotExpr& node) override;
    void visit(ArrayAccess& node) override;
    void visit(MonitorStmt& node) override;
    void visit(BegSR& node) override;
    void visit(ExSR& node) override;
    void visit(GotoStmt& node) override;
    void visit(TagStmt& node) override;
    void visit(MoveStmt& node) override;
    void visit(CallStmt& node) override;
    void visit(SortAStmt& node) override;
    void visit(ExceptStmt& node) override;
    void visit(ResetStmt& node) override;
    void visit(ClearStmt& node) override;
    void visit(DumpStmt& node) override;
    void visit(IndicatorExpr& node) override;
    void visit(EvalCorrStmt& node) override;
    void visit(EvalRStmt& node) override;
    void visit(LeaveSRStmt& node) override;
    void visit(DeallocStmt& node) override;
    void visit(TestStmt& node) override;
    void visit(ForEachStmt& node) override;
    void visit(InExpr& node) override;
    void visit(DclEnum& node) override;
    void visit(ExecSqlStmt& node) override;
    void visit(SndMsgStmt& node) override;
    void visit(XmlIntoStmt& node) override;
    void visit(DataIntoStmt& node) override;
    void visit(DataGenStmt& node) override;
    void visit(DataInStmt& node) override;
    void visit(DataOutStmt& node) override;
    void visit(DataUnlockStmt& node) override;
    void visit(OpenCloseStmt& node) override;
    void visit(CallpStmt& node) override;
    void visit(ChainStmt& node) override;
    void visit(ReadStmt& node) override;
    void visit(ReadcStmt& node) override;
    void visit(ReadeStmt& node) override;
    void visit(ReadpStmt& node) override;
    void visit(ReadpeStmt& node) override;
    void visit(WriteStmt& node) override;
    void visit(UpdateStmt& node) override;
    void visit(DeleteStmt& node) override;
    void visit(SetllStmt& node) override;
    void visit(SetgtStmt& node) override;
    void visit(ExfmtStmt& node) override;
    void visit(Program& node) override;

private:
    std::ostringstream out_;
    std::ostringstream expr_;
    int indent_ = 1;
    bool in_procedure_ = false;
    int proc_depth_ = 0;   // > 1 inside a procedure nested in another
    std::set<std::string> nested_proc_names_;   // every procedure inside another
    // DEFAULT(value) of each prototype's parameters, by procedure name
    std::map<std::string, std::vector<std::shared_ptr<Expression>>> proto_param_dflt_;
    std::set<std::string> omit_defaulted_;   // *OMIT parameters with a DEFAULT, in this procedure
    bool uses_indicators_ = false;
    int current_proc_parm_count_ = 0;
    bool has_nopass_params_ = false;
    std::string current_proc_name_;
    const DclProc* current_proc_node_ = nullptr;   // the procedure being emitted
    std::map<std::string, int> based_ds_len_;       // a BASED data structure's length in bytes
    std::set<std::string> based_view_names_;        // the views made for LIKEDS subfields of one
    std::vector<std::unique_ptr<DclDS>> synthetic_ds_;  // and the layouts they own
    std::set<std::string> global_decl_names_;       // the main source section's standalone fields
    std::map<std::string, const DclS*> global_dcls_; // and their declarations
    // True while emitting a function with no return value, so a bare RPG
    // RETURN emits `return;` rather than `return 0;` (which does not
    // compile in a void function). Set for a DCL-PROC with no return type
    // and for the *ENTRY PLIST entry point.
    bool void_return_ = false;
    // *ENTRY PLIST parameter names. These are declared by ordinary D-specs
    // *and* are the entry function's C++ parameters, so their local
    // declarations are suppressed — the parameter is the one storage
    // location the caller's address refers to.
    std::set<std::string> entry_params_;
    std::string datfmt_; // default date format (e.g., "*ISO", "*USA", "*MDY")
    std::string timfmt_; // default time format
    bool debug_mode_ = false; // emit #line directives for source-level debugging
    std::string source_file_; // absolute path to the .rpgle source file

    bool uses_sql_ = false;   // program contains EXEC SQL statements
    bool uses_xml_ = false;   // program contains XML-INTO statements
    bool uses_json_ = false;  // program contains DATA-INTO / DATA-GEN statements (JSON)
    bool uses_csv_ = false;   // program contains DATA-INTO / DATA-GEN with %PARSER('CSV')
    bool uses_psds_ = false;  // program declares a PSDS
    bool uses_rla_  = false;   // program uses file I/O opcodes or DCL-F DISK
    bool uses_dspf_ = false;   // program uses DCL-F WORKSTN
    bool uses_flatfile_ = false; // program uses a program-described (I-spec/O-spec) file

    std::map<std::string, ExternalFileDesc> ext_file_descs_; // from pre-pass
    std::map<std::string, DspfFileInfo>     dspf_descs_;      // from .dspfd pre-pass
    std::vector<std::string> dspf_includes_; // WORKSTN files whose _dspf.h to include, in source order
    bool at_file_scope_ = false;             // emitting the module-global block
    bool sr_at_file_scope_ = false;          // emitting the mainline's subroutines as functions
    bool sr_predeclared_ = false;            // a procedure's subroutines: assign the std::function
    std::string shared_program_;             // rpgc -shared: the exported program name
    bool uses_pgm_calls_ = false;            // EXTPGM/CALL: include rpg_call_runtime.h
    bool uses_regex_ = false;                // %MATCHES etc.: include rpg_regex_runtime.h
    std::map<std::string, const DclPR*> pgm_protos_; // EXTPGM prototypes by name
    // How the main procedure ends: the program's exit status, or, in a
    // called program, 0 (its wrapper decides success).
    std::string mainEnd() const { return shared_program_.empty() ? "rpg_main_end()" : "0"; }
    void emitProgramExport(const Program& node);
    // Emitting a subroutine's body: a RETURN there returns from the program
    // or procedure, not just the subroutine (the subroutine is a C++
    // function or lambda), so it records that and the caller of EXSR acts
    // on it. See visit(ReturnStmt) and visit(ExSR).
    bool in_subroutine_ = false;
    bool debug_dump_ = false;   // the program's CTL-OPT DEBUG enables DUMP
    bool nolenchk_ = false;    // CTL-OPT OPTION(*NOLENCHK)
    std::string afterSubroutine() const;
    std::vector<std::string> deferred_init_; // statements a file-scope decl needs run in main()
    std::map<std::string, DclF*> file_defs_;  // DCL-F nodes by name
    // Program-described I-spec/O-spec layouts, collected in a first pass
    // over Program::statements (fixed_reader.cpp constructs these AST
    // nodes directly — no free-form equivalent exists to bridge through).
    std::map<std::string, std::vector<IRecordFormat*>> flat_input_formats_;
    std::map<std::string, std::vector<ORecordFormat*>> flat_output_formats_;
    void emitOutputRecord(const std::string& file, ORecordFormat& fmt, const char* op);
    std::map<std::string, int> flat_record_len_; // resolved record length, keyed by file name
    std::map<std::string, std::string> flat_paths_; // C++ expression for the file a flat file opens
    std::vector<std::string> deferred_flat_opens_;  // EXTFILE(var) files opened as the program starts
    std::string conf_dsn_;    // from rpgc.conf, for auto-connect

    void emitIndent();
    void emitLineDirective(int line);
    // -g: marks that the code which follows is the compiler's own, not an
    // RPG statement's (resolveLineMarkers turns it into a #line naming the
    // generated .cpp), so a debugger does not credit it to the RPG line
    // before it.
    void emitGeneratedLine();
    // -g: the code which follows, up to the next statement's #line, has no
    // RPG line at all (DWARF line 0): a closing brace, "} else {", a loop's
    // jump back. A debugger neither stops on it nor steps into it.
    void emitNoLine();
    // -g: a debugger knows a variable by its C++ name, which is uppercase
    // (AMT); the RPG programmer types amt. emitDebugAlias marks a line for a
    // lowercase reference to it ("auto& amt = AMT;"), which
    // resolveDebugAliases writes out once the whole file is known -- or
    // drops, when the lowercase name is already in use there, so an alias
    // never shadows anything the generated code names.
    void emitDebugAlias(const std::string& alias, const std::string& target);
    void emitDebugAlias(const std::string& name);
    // The mainline's variables again, as locals of main() and of the
    // mainline's subroutines, so a debugger's Locals view shows them there:
    // they are file-scope C++ variables, which it lists only among the
    // globals, and those are mostly the C++ library's.
    void emitGlobalDebugAliases();
    static std::string resolveDebugAliases(const std::string& code);
    std::vector<std::pair<std::string, std::string>> global_aliases_;
    void emitDclS(DclS& node);
    int cur_stmt_line_ = 0; // line of the statement being emitted, for diagnostics
    // IBM i rejects a qualified reference (ds.field) to a DS that is not
    // QUALIFIED; reports it once per DS/field pair.
    void checkQualifiedRef(const std::string& ds, const std::string& field);
    std::set<std::string> reported_unqual_refs_;
    bool in_bare_subfield_ = false; // emitting a bare subfield name as DS.field
    void emitStatements(std::vector<std::unique_ptr<Statement>>& stmts);
    std::string emitExpr(Expression& expr);
    // The %DATA options followed by the %PARSER/%GEN options, as one string
    // the built-in handlers search for their settings.
    std::string csvOptions(Expression* data_opts, Expression* handler_opts);
    // Checks the array a %LOOKUPxx / %TLOOKUPxx searches (see codegen.cpp).
    void checkLookupArray(BIFCall& node);
    std::string ctdataElement(const DclS& node, const std::string& text);
    std::string formatArg(Expression& e);
    bool isTextOrNumber(const Expression& e) const;
    std::map<std::string, int> array_sort_;
    std::map<std::string, int> array_dim_;
    std::map<std::string, std::string> dtaara_name_vars_; // field -> variable in DTAARA(var)   // array -> DIM (the maximum, for *VAR/*AUTO)  // array -> 1 ASCEND, -1 DESCEND, 0 neither
    // digits: an integer's size; INT(20) and UNS(20) need 64 bits.
    std::string typeToString(RPGType type, int length = 0, int digits = 0);
    int declaredDigits(const std::string& name) const;
    std::string declaredDtFormat(const std::string& name, RPGType type) const;
    std::string paramTypeToString(const ParamDecl& p);
    std::string paramTypeDefault(const ParamDecl& p);
    int countRequiredParams(const std::vector<ParamDecl>& params);
    std::string fieldTypeDefault(RPGType type, int length);
    std::string figConstValue(const std::string& name, RPGType type, const std::string& var_name);
    std::string figConstValueLen(const std::string& name, RPGType type, int length);
    // Declared attributes of a field reference — a standalone name, or a
    // DS subfield reached as ds.f, ds(i).f or through nested LIKEDS.
    struct FieldAttrs { bool known = false; RPGType type = RPGType::INT10; int length = 0; int digits = 0; int decimals = 0; };
    FieldAttrs attrsOf(const Expression& e) const;
    FieldAttrs attrsOfName(const std::string& cppName) const;
    std::string abiEncode(const std::string& v, const FieldAttrs& a, const std::string& likeds) const;
    std::string abiStore(const std::string& target, const std::string& ptr, const FieldAttrs& a,
                         const std::string& likeds) const;
    std::string programCall(const std::string& nameExpr,
                            const std::vector<std::pair<std::string, FieldAttrs>>& args,
                            const std::vector<std::string>& likeds,
                            const std::vector<bool>& writeBack);
    // Wraps `rhs` so the value assigned fits a target of this declaration.
    // Scale: CHAR/VARCHAR length and numeric scale only (data arriving from
    // SQL, XML or a file). Overflow: also raise status 103 when a numeric
    // value's integer digits don't fit (EVAL, RETURN, VALUE parameters).
    // HighTrunc: drop excess high-order digits instead (the fixed-format
    // arithmetic opcodes, marked EVAL(T)).
    enum class FitMode { Scale, Overflow, HighTrunc };
    // OVERLOAD resolution, as IBM i does it: a call goes to the one
    // candidate its arguments fit; none is RNF3245, several RNF3246.
    enum class ArgCat { Unknown, Numeric, Char, Date, Time, Timestamp, Ind, Pointer, DS, Omit };
    static ArgCat typeCategory(RPGType t);
    ArgCat argCategory(const Expression& e) const;
    void dsAsChars(std::unique_ptr<Expression>& e);
    void indAsChars(std::unique_ptr<Expression>& e);
    bool checkSubstOperands(BIFCall& bif, bool target, int line);
    // false: an error was reported, and call.args is no longer usable.
    bool placeNamedArgs(FuncCall& call);
    std::vector<std::string> listElements(const rpg::DclS& node);
    void checkCallArgs(const std::string& proc, const ProcInterface& sig,
                       const std::vector<std::unique_ptr<Expression>>& args, int line);
    void checkAssignTypes(const Expression& target, const Expression& value, int line);
    static bool isSpecialDataArea(const std::string& da);
    std::vector<std::pair<std::string, std::string>> dataAreasOf(const std::string& name,
                                                                  bool lockable_only);
    enum class Fit { No, Yes, Maybe };   // Maybe: an argument's type is unknown
    Fit candidateFit(const ProcInterface& sig, const std::vector<std::unique_ptr<Expression>>& args) const;
    std::string resolveOverload(const FuncCall& call);
    std::map<std::string, std::vector<std::string>> overloads_;   // name -> candidates
    std::map<std::string, ArgCat> const_cats_;   // DCL-C and enum constants
    // DCL-ENUM name -> its constants as C++ names (ENUM.X when QUALIFIED).
    std::map<std::string, std::vector<std::string>> enum_members_;
    std::string fitValue(RPGType type, int length, int decimals, const std::string& rhs) const;
    std::string fitValue(const FieldAttrs& a, const std::string& rhs, FitMode mode = FitMode::Scale) const;
    // "X = fit(X);" for a target assigned by something other than EVAL, or "".
    std::string refitStmt(const FieldAttrs& a, const std::string& target) const;
    void emitSqlIntoRefit(const std::string& decl, const std::string& target);
    FieldAttrs current_return_attrs_; // declared return of the procedure being emitted
    std::set<std::string> const_params_; // CONST parameters of the procedure being emitted
    std::string cppParamName(const ParamDecl& p) const;
    std::string arrayElementInit(const rpg::DclS& node);
    int displayLength(Expression& e);
    std::map<std::string, std::string> vector_fill_; // varying array -> new-element value
    std::set<std::string> varying_arrays_; // DIM(*VAR) / DIM(*AUTO), held as std::vector
    std::map<std::string, int> auto_arrays_;  // DIM(*AUTO:max): name -> max
    // An element of array `arr`, 1-based and bounds-checked (status 121).
    std::string elemRef(const std::string& arr, const std::string& index) const;
    std::string subExpr(Expression& expr);
    // Subfield name -> its DS, for a DS without QUALIFIED, whose subfields
    // are referenced by bare name in RPG.
    std::map<std::string, std::string> unqualified_subfields_;
    // LIKEDS parameters of the procedure being emitted: name -> DS it is like
    std::map<std::string, std::string> likeds_params_;
    std::set<std::string> proc_params_;   // every parameter of the procedure being emitted
    void registerExtField(const std::string& fvar, const ExtField& f);
    const DclDS* dsOfName(const std::string& name) const;
    const DclDS* dsOfExpr(const Expression& e) const;
    const DclDS* resolveDsDef(const std::string& name) const;
    std::string emitInzValue(const rpg::DclS& node);

    // XML-INTO codegen helpers
    void emitXmlFieldAssignments(DclDS* ds, const std::string& target, const std::string& xml_src);

    // DATA-INTO / DATA-GEN codegen helpers (JSON)
    void emitJsonFieldAssignments(DclDS* ds, const std::string& target, const std::string& json_src);
    void emitJsonFieldGeneration(DclDS* ds, const std::string& source, const std::string& out_var, bool first);

    // DATA-INTO / DATA-GEN codegen helpers (CSV)
    void emitCsvFieldAssignments(DclDS* ds, const std::string& target,
                                  const std::string& csv_doc, const std::string& row_idx);
    void emitCsvFieldGeneration(DclDS* ds, const std::string& source, const std::string& out_var);

    // SQL codegen helpers
    void emitSqlBindParam(const std::string& var, int index, const std::string& handle = "__hstmt");
    void emitSqlBindParamWithInd(const std::string& var, const std::string& ind_var, int index, const std::string& handle = "__hstmt");
    void emitSqlBindCol(const std::string& var, int index, const std::string& handle = "__hstmt");
    // Expand DS host variables into qualified field names (e.g., :row → ROW.ID, ROW.NAME, ...)
    std::vector<std::string> expandSqlIntoVars(const std::vector<std::string>& vars);
    std::string sqlHostRef(const std::string& name) const;
    std::string sqlHostValue(const std::string& name);
    std::vector<HostVarWithInd> expandSqlIntoVarsWithInd(const std::vector<HostVarWithInd>& vars);
    std::vector<std::pair<std::string, std::string>> multiRowTargets(const std::vector<std::string>& vars);
    std::string expandDsArrayHostVars(const std::string& sql);
    // A DS's initial state beyond the blank storage its struct starts with
    // (see visit(DclDS)): `dft` gives every subfield its type's default (INZ
    // on the DS), `subf` applies the subfields' own INZ values. `decl` names
    // the declaration whose subfields `layout` describes.
    void emitDsInit(const std::string& target, const std::string& decl, const DclDS& layout,
                    bool dft, bool subf, bool isArray);
    // How a DS is initialized: the layout it takes its subfields from (its
    // own, or its LIKEDS parent's), and the emitDsInit flags. nullptr when
    // nothing is to be done.
    const DclDS* dsInitPlan(const DclDS& ds, bool& dft, bool& subf) const;
    void emitLocalDsInstance(const DclDS& node);
    void emitBasedDs(DclDS& node);
    int emitViewStruct(DclDS& node, bool root);
    std::string accessorPath(const std::string& qname) const;
    std::string unqualArray(const std::string& name) const;
    void emitBasedDsInstance(const DclDS& node);
    bool pointerDeclared(const std::string& name) const;
    void emitClearDs(const std::string& target, const std::string& decl,
                     const DclDS& layout, bool isArray, int depth);
    static std::string escapeSqlForCpp(const std::string& sql);
    static std::string sqlCommentText(const std::string& sql);

    // RLA codegen helpers
    void emitRlaFileOpen(const std::string& fname, const ExternalFileDesc& desc, bool keyed,
                         bool explicitOpen = false);
    std::string rlaFieldVar(const std::string& fname, const std::string& fieldName) const;
    std::string rlaKeyColName(const std::string& fname) const;
    std::string rlaColumnList(const ExternalFileDesc& desc) const;
    std::string rlaParamList(const ExternalFileDesc& desc, size_t count) const;
    void emitRlaFetchBind(const std::string& fname, const ExternalFileDesc& desc,
                          const std::string& stmtVar);
    void emitRlaCopyBack(const std::string& fname, const ExternalFileDesc& desc,
                         const std::string& stmtVar, const std::string& rcVar);

    // Track DS definitions for LIKEDS resolution
    std::map<std::string, DclDS*> ds_defs_;

    // Track variable types and whether they have INZ for RESET/CLEAR
    std::map<std::string, RPGType> var_types_;
    std::map<std::string, int> var_lengths_; // for CHAR length
    std::map<std::string, int> var_digits_;   // for PACKED/ZONED digit count
    std::map<std::string, int> var_decimals_; // for PACKED/ZONED decimal places (scale)

    // Decimal positions declared for whatever `expr` names, or -1 when the
    // expression is not a plain reference to a declared field (an arbitrary
    // arithmetic expression has no declaration to consult).
    int operandDecimals(const rpg::Expression* expr) const;
    // The decimal scale of a numeric expression, by IBM i's rules for the
    // operators it covers: + and - take the larger scale, * the sum. False
    // when that cannot be worked out here (division, FLOAT, an unknown
    // operand). `decimal` is set when a PACKED/ZONED value or a decimal
    // literal takes part, i.e. the result is not a plain integer.
    bool decimalScale(const rpg::Expression& e, int& dec, bool& decimal) const;
    // Digit positions an edit code lays out for a declared numeric field:
    // PACKED/ZONED digits, INT/UNS length; 0 when unknown.
    static int editDigits(const FieldAttrs& a);

    // DS name -> the subfields of it that are OVERLAY views rather than
    // storage. A view is reached through a member function, so `ds.field`
    // has to be emitted as `ds.field()`; this is what tells DotExpr which
    // ones those are.
    std::map<std::string, std::set<std::string>> overlay_subfields_;
    std::map<std::string, std::string> var_datfmt_; // per-field DATFMT (DATE fields)
    std::map<std::string, std::string> var_timfmt_; // per-field TIMFMT (TIME fields)
    std::set<std::string> has_inz_; // variables with INZ values
    std::set<std::string> array_vars_; // DIM array variables
    std::set<std::string> nopass_procs_; // procs with *NOPASS params
    std::map<std::string, std::vector<ParamDecl>> nopass_proc_params_; // full param info
    std::map<std::string, std::string> extproc_map_; // RPG name → C++ name (EXTPROC/EXTPGM)
    std::map<std::string, ProcInterface> proc_sigs_; // all proc/prototype signatures (for OVERLOAD)
    std::map<std::string, std::string> dtaara_vars_; // varname → data area name
    std::map<std::string, std::vector<std::string>> cursor_host_vars_; // cursor name → host vars for binding at OPEN
};

} // namespace rpg

#endif // CODEGEN_H
