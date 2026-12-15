# typed: true

class NotExemptClass < StandardError # error: `NotExemptClass` cannot be a `class` that defines behavior, because packages are nested under `NotExemptClass`
end
