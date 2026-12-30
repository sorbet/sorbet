#ifndef RUBY_PARSER_NODE_HH
#define RUBY_PARSER_NODE_HH

#include <memory>

namespace ruby_parser {

// The grammar owns nodes but does not inspect their concrete syntax-tree types.
class ForeignNode {
public:
    virtual ~ForeignNode() = default;
};
using NodePtr = std::unique_ptr<ForeignNode>;

} // namespace ruby_parser

#endif
