require "mkmf"

# Build the Ruby C extension against the repo's C core.
# From langs/ruby:  ruby ext/extconf.rb && make -f ext/Makefile
ROOT = File.expand_path("../../..", __dir__)

$INCFLAGS << " -I#{ROOT}/src/include"
$LIBPATH  << "#{ROOT}/build"
$LDFLAGS  << " #{ROOT}/build/libatto_abi.a"
$srcs = [File.join(File.dirname(File.expand_path(__FILE__)), "atto_abi.c")]

create_makefile("atto_abi")