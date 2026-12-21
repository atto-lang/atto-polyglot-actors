# demo — echo actor through the console host.
#
# From langs/ruby:
#   ruby ext/extconf.rb && make -f Makefile
#   ruby demo.rb

require_relative "atto_abi"

actor = Atto::Actor.spawn do |_actor_pid, msg|
  { "echoed" => msg }
end

reply = actor.send("hello from ruby")
puts "ruby actor pid=#{actor.pid} echoed=#{reply.inspect}"

abort("unexpected reply: #{reply.inspect}") unless reply == { "echoed" => "hello from ruby" }