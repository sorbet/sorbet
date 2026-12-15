# typed: false

class OnlySuperclass
  def m; end
end

module OnlyInclude
  def m; end
end

module OnlyExtend
  def m; end
end

class IncludeOnOtherReceiver
  def m; end
end

class StructAssign
  def m; end
end

class StructAssignWithBlock
  def m; end
end

class DataAssign
  def m; end
end

class ClassNewAssign
  def m; end
end
