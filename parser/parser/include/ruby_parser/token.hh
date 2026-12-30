#ifndef RUBY_PARSER_TOKEN_HH
#define RUBY_PARSER_TOKEN_HH

#include <cstddef>
#include <memory>
#include <string>

// Bison reserves raw token kinds 0 (EOF), 1 (error), and 2 (undefined).
#define RUBY_PARSER_TOKEN_TYPES(XX) \
    XX(kCLASS, = 3)                 \
    XX(kMODULE)                     \
    XX(kDEF)                        \
    XX(kUNDEF)                      \
    XX(kBEGIN)                      \
    XX(kRESCUE)                     \
    XX(kENSURE)                     \
    XX(kEND)                        \
    XX(kIF)                         \
    XX(kUNLESS)                     \
    XX(kTHEN)                       \
    XX(kELSIF)                      \
    XX(kELSE)                       \
    XX(kCASE)                       \
    XX(kWHEN)                       \
    XX(kWHILE)                      \
    XX(kUNTIL)                      \
    XX(kFOR)                        \
    XX(kBREAK)                      \
    XX(kNEXT)                       \
    XX(kREDO)                       \
    XX(kRETRY)                      \
    XX(kIN)                         \
    XX(kDO)                         \
    XX(kDO_COND)                    \
    XX(kDO_BLOCK)                   \
    XX(kDO_LAMBDA)                  \
    XX(kRETURN)                     \
    XX(kYIELD)                      \
    XX(kSUPER)                      \
    XX(kSELF)                       \
    XX(kNIL)                        \
    XX(kTRUE)                       \
    XX(kFALSE)                      \
    XX(kAND)                        \
    XX(kOR)                         \
    XX(kNOT)                        \
    XX(kIF_MOD)                     \
    XX(kUNLESS_MOD)                 \
    XX(kWHILE_MOD)                  \
    XX(kUNTIL_MOD)                  \
    XX(kRESCUE_MOD)                 \
    XX(kALIAS)                      \
    XX(kDEFINED)                    \
    XX(klBEGIN)                     \
    XX(klEND)                       \
    XX(k__LINE__)                   \
    XX(k__FILE__)                   \
    XX(k__ENCODING__)               \
    XX(tIDENTIFIER)                 \
    XX(tFID)                        \
    XX(tGVAR)                       \
    XX(tIVAR)                       \
    XX(tCONSTANT)                   \
    XX(tLABEL)                      \
    XX(tCVAR)                       \
    XX(tNTH_REF)                    \
    XX(tBACK_REF)                   \
    XX(tSTRING_CONTENT)             \
    XX(tINTEGER)                    \
    XX(tFLOAT)                      \
    XX(tUPLUS)                      \
    XX(tUMINUS)                     \
    XX(tUNARY_NUM)                  \
    XX(tPOW)                        \
    XX(tCMP)                        \
    XX(tEQ)                         \
    XX(tEQQ)                        \
    XX(tNEQ)                        \
    XX(tEQL)                        \
    XX(tGEQ)                        \
    XX(tLEQ)                        \
    XX(tANDOP)                      \
    XX(tOROP)                       \
    XX(tMATCH)                      \
    XX(tNMATCH)                     \
    XX(tDOT)                        \
    XX(tDOT2)                       \
    XX(tDOT3)                       \
    XX(tAREF)                       \
    XX(tASET)                       \
    XX(tLSHFT)                      \
    XX(tRSHFT)                      \
    XX(tCOLON2)                     \
    XX(tCOLON3)                     \
    XX(tOP_ASGN)                    \
    XX(tASSOC)                      \
    XX(tLPAREN)                     \
    XX(tLPAREN2)                    \
    XX(tRPAREN)                     \
    XX(tLPAREN_ARG)                 \
    XX(tLBRACK)                     \
    XX(tLBRACK2)                    \
    XX(tRBRACK)                     \
    XX(tLBRACE)                     \
    XX(tLBRACE_ARG)                 \
    XX(tSTAR)                       \
    XX(tSTAR2)                      \
    XX(tAMPER)                      \
    XX(tAMPER2)                     \
    XX(tTILDE)                      \
    XX(tPERCENT)                    \
    XX(tDIVIDE)                     \
    XX(tDSTAR)                      \
    XX(tPLUS)                       \
    XX(tMINUS)                      \
    XX(tLT)                         \
    XX(tGT)                         \
    XX(tPIPE)                       \
    XX(tBANG)                       \
    XX(tCARET)                      \
    XX(tLCURLY)                     \
    XX(tRCURLY)                     \
    XX(tBACK_REF2)                  \
    XX(tSYMBEG)                     \
    XX(tSTRING_BEG)                 \
    XX(tXSTRING_BEG)                \
    XX(tREGEXP_BEG)                 \
    XX(tREGEXP_OPT)                 \
    XX(tWORDS_BEG)                  \
    XX(tQWORDS_BEG)                 \
    XX(tSYMBOLS_BEG)                \
    XX(tQSYMBOLS_BEG)               \
    XX(tSTRING_DBEG)                \
    XX(tSTRING_DVAR)                \
    XX(tSTRING_END)                 \
    XX(tSTRING_DEND)                \
    XX(tSTRING)                     \
    XX(tSYMBOL)                     \
    XX(tNL)                         \
    XX(tEH)                         \
    XX(tCOLON)                      \
    XX(tCOMMA)                      \
    XX(tSPACE)                      \
    XX(tSEMI)                       \
    XX(tLAMBDA)                     \
    XX(tLAMBEG)                     \
    XX(tCHARACTER)                  \
    XX(tRATIONAL)                   \
    XX(tIMAGINARY)                  \
    XX(tLABEL_END)                  \
    XX(tANDDOT)                     \
    XX(tRATIONAL_IMAGINARY)         \
    XX(tFLOAT_IMAGINARY)            \
    XX(tBDOT2)                      \
    XX(tBDOT3)                      \
    XX(tBEFORE_EOF)

namespace ruby_parser {
enum class token_type : int {
#ifndef YYBISON
    eof = 0,
    error = -1, // Ragel sentinel, never a Bison symbol kind
#define XX(name, ...) name __VA_ARGS__,
    RUBY_PARSER_TOKEN_TYPES(XX)
#undef XX
#endif
};

class token {
    token_type _type;
    size_t _start;
    size_t _end;
    std::string_view _string;
    size_t _lineStart;

public:
    token(token_type type, size_t start, size_t end, std::string_view str, size_t line);
    // Don't allow people to rely on implicit conversion to std::string_view:
    // they should make sure their string views live in storage that will outlive
    // the lexer.
    token(token_type type, size_t start, size_t end, const std::string &str, size_t lineStart) = delete;

    token_type type() const;
    size_t start() const;
    size_t end() const;
    void setEnd(size_t end);
    size_t lineStart() const;
    std::string_view view() const;
    std::string asString() const;

    static std::string_view tokenTypeName(token_type type) {
#ifndef YYBISON
        switch (type) {
            case token_type::eof:
                return "eof";
            case token_type::error:
                return "error";
#define XX(name, ...)      \
    case token_type::name: \
        return std::string_view(#name);
                RUBY_PARSER_TOKEN_TYPES(XX)
#undef XX
        }
#endif
    }
};

using token_t = token *;
} // namespace ruby_parser

std::ostream &operator<<(std::ostream &o, const ruby_parser::token &token);

#endif
