# typed: strict

pid = Process.spawn('ls -al')
Process.wait pid

env = {'VAR' => 'VAL'}
options = T.let({out: File::NULL}, T::Hash[Symbol, T.untyped])
Process.spawn('echo', 'hello', out: :err)
Process.spawn(env, 'echo', 'hello', out: :err)
Process.spawn(['echo', 'echo'], 'hello')
Process.spawn(env, ['echo', 'echo'], 'hello', out: :err)
Process.spawn('echo', options)
Process.spawn('echo', **options)
Process.spawn('echo', [:out, :err] => File::NULL)
T.reveal_type(Process.spawn('echo')) # error: Revealed type: `Integer`

Process.spawn # error: Not enough arguments provided for method `Process.spawn`. Expected: `1+`, got: `0`
Process.spawn('echo', 1) # error: Expected `T.any(String, [String, String])` but found `Integer(1)` for argument `argv0`
