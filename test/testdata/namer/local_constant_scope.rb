# typed: true

namespace = Object
class namespace::Inner # error: Unsupported constant scope
end
module namespace::Nested # error: Unsupported constant scope
end
namespace::VALUE = 1 # error: Dynamic constant references are unsupported
