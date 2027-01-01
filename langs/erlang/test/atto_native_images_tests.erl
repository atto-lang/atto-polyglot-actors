%% Compiled Atto actors next to Erlang actors, using the images `make images` builds.
-module(atto_native_images_tests).
-include_lib("eunit/include/eunit.hrl").

-define(IMAGES, "../../build/images/").

native_images_test_() ->
    [{Name, {timeout, 60, F}} || {Name, F} <- [
        {"calls, code swap and migration", fun calls_swap_and_migration/0},
        {"an .attoabi file says whether the actor replies", fun attoabi/0},
        {"an Erlang actor talks to a compiled one", fun mixed_actors/0},
        {"failures stay contained", fun failures/0},
        {"refused images", fun refused/0}]].

load(Name) -> load(Name, #{}).
load(Name, Opts) -> atto_actors:load_image(?IMAGES ++ Name ++ ".image", <<"Counter">>, Opts).

counter(Rt) -> counter(Rt, #{reply => <<"Total">>}).
counter(Rt, Opts) -> atto_actors:spawn_native(Rt, <<"counter">>, load("v1"), Opts#{message => <<"Add">>}).

add(Rt, Id, N) ->
    {{<<"Total">>, V}, Rt1} = atto_actors:call(Rt, Id, <<"Add">>, N),
    {V, Rt1}.

kinds(Rt) -> [K || {_, K, _} <- atto_actors:controls(Rt)].

calls_swap_and_migration() ->
    {A, Rt1} = counter(atto_actors:new()),
    {B, Rt2} = counter(Rt1),
    {5, Rt3} = add(Rt2, A, 5),
    {100, Rt4} = add(Rt3, B, 100),
    ok = atto_actors:publish(Rt4, A, load("doubles")),
    {15, Rt5} = add(Rt4, A, 5),
    ?assertError({atto, state, _}, atto_actors:publish(Rt5, A, load("renames"))),
    ok = atto_actors:publish(Rt5, A, load("adds_field", #{manifest => ?IMAGES "adds_field.manifest"})),
    {16006, Rt6} = add(Rt5, A, 1),
    Abi = atto_actors:abi_json(Rt6, A),
    [?assertNotEqual(nomatch, binary:match(Abi, F)) || F <- [<<"\"total\"">>, <<"\"seen\"">>]],
    ?assert(lists:member(upgraded, kinds(Rt6))),
    atto_actors:close(Rt6).

attoabi() ->
    Abi = fun(Name) -> #{manifest => ?IMAGES ++ Name ++ ".attoabi"} end,
    Spawn = fun(Rt, Name, Image, Opts) -> atto_actors:spawn_native(Rt, Name, Image, Opts) end,
    {A, Rt1} = Spawn(atto_actors:new(), <<"a">>, load("adds_field", Abi("adds_field")), #{}),
    {{<<"Reply">>, 1006}, Rt2} = atto_actors:call(Rt1, A, <<"Message">>, 1),
    Silent = load("v1", Abi("silent")),
    {B, Rt3} = Spawn(Rt2, <<"b">>, Silent, #{}),
    ?assertError({atto, no_reply, _}, atto_actors:call(Rt3, B, <<"Message">>, 1)),
    ?assertError({atto, invalid_arg, _}, Spawn(Rt3, <<"c">>, Silent, #{reply => <<"Total">>})),
    ?assertError({atto, abi_mismatch, _}, load("v1", Abi("adds_field"))),
    atto_actors:close(Rt3).

mixed_actors() ->
    {Native, Rt1} = counter(atto_actors:new()),
    Self = self(),
    P = atto_actors:protocol(#{receives => #{'Go' => i64, 'Total' => i64}, sends => #{'Add' => i64}}),
    {Relay, Rt2} = atto_actors:spawn(Rt1, <<"relay">>, P, fun
        (T = #{type := <<"Go">>}) -> atto_actors:send(T, Native, <<"Add">>, atto_actors:value(T));
        (T) -> Self ! {total, atto_actors:value(T)}
    end),
    atto_actors:send(Rt2, Relay, <<"Go">>, 20),
    atto_actors:send(Rt2, Relay, <<"Go">>, 22),
    {_, Rt3} = atto_actors:run(Rt2),
    ?assertEqual([20, 42], [receive {total, V} -> V after 0 -> none end || _ <- [1, 2]]),
    ?assertError({atto, no_such_actor, _}, atto_actors:publish(Rt3, Relay, load("v1"))),
    ?assertError({atto, state, _}, atto_actors:upgrade(Rt3, Native, P, fun(_) -> ok end)),
    atto_actors:close(Rt3).

failures() ->
    {A, Rt1} = counter(atto_actors:new()),
    {B, Rt2} = counter(Rt1),
    {Quiet, Rt3} = counter(Rt2, #{}),
    ?assertError({atto, guest_fault, _}, add(Rt3, A, -5)),
    ?assertEqual(failed, atto_actors:state(Rt3, A)),
    ?assertError({atto, no_reply, _}, atto_actors:call(Rt3, Quiet, <<"Add">>, 1)),
    {13, Rt4} = add(Rt3, B, 13), % the fixture refuses to convert 13
    ok = atto_actors:publish(Rt4, B, load("converts")),
    {14, Rt5} = add(Rt4, B, 1),
    ?assert(lists:member(rolled_back, kinds(Rt5))),
    atto_actors:close(Rt5).

refused() ->
    {ok, Text} = file:read_file(?IMAGES "v1.sha256"),
    Sha = string:trim(Text),
    load("v1", #{sha256 => Sha}),
    ?assertError({atto, invalid_arg, _}, load("doubles", #{sha256 => Sha})),
    ?assertError({atto, abi_mismatch, _}, load("unstubbed")),
    ?assertError({atto, abi_mismatch, _}, load("v1", #{manifest => ?IMAGES "adds_field.manifest"})),
    ?assertError({enoent, _}, load("missing")),
    ?assertError(badarg, load("v1", #{sha256 => <<"abcd">>})).
