# Builds priv/atto_actors_nif.so (statically including the native core) and runs eunit.
ROOT := ../..
ERL_INC := $(shell erl -noshell -eval 'io:format("~s/erts-~s/include", [code:root_dir(), erlang:system_info(version)]), halt().')
ifeq ($(shell uname -s),Darwin)
  NIF_LINK := -bundle -undefined dynamic_lookup
else
  NIF_LINK := -shared -fPIC -lpthread -ldl
endif

.PHONY: all test clean
all: priv/atto_actors_nif.so ebin/atto_actors.beam

CORE := $(ROOT)/src/actor.c $(ROOT)/src/native_image.c
priv/atto_actors_nif.so: c_src/atto_actors_nif.c $(CORE) $(wildcard $(ROOT)/src/include/atto/*.h)
	mkdir -p priv
	$(CC) -std=c11 -O2 -fPIC -fvisibility=hidden -Wall -Werror -I$(ERL_INC) -I$(ROOT)/src/include \
	  c_src/atto_actors_nif.c $(CORE) $(NIF_LINK) -o $@

ebin/atto_actors.beam: src/*.erl test/*.erl
	mkdir -p ebin
	erlc -Wall -o ebin src/*.erl test/*.erl

test: all
	$(MAKE) -s -C $(ROOT) images
	ATTO_ERLANG_PRIV=priv erl -noshell -pa ebin -eval \
	  'case eunit:test([atto_actors_tests, atto_native_images_tests], [verbose]) of ok -> halt(0); _ -> halt(1) end.'

clean:
	rm -rf priv ebin
