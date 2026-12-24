# typed: true
# selective-apply-code-action: refactor.extract
# enable-experimental-lsp-extract-to-variable: true

def compound_assignment_condition(local, value)
  if local ||= value
#              ^^^^^ apply-code-action: [A] Extract Variable (this occurrence only)
    puts(local)
  end
end
