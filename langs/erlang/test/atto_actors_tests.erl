%% Conformance scenario for the Erlang binding (mirrors src/tests/test_core.c).
-module(atto_actors_tests).
-include_lib("eunit/include/eunit.hrl").

counter_proto() ->
    atto_actors:protocol(#{receives => #{'Inc' => i64, 'Get' => unit, 'Boom' => unit},
                           sends => #{'Value' => i64}, fields => #{count => {i64, 0}}}).

counter(T = #{type := <<"Inc">>}) -> atto_actors:set_i64(T, count, atto_actors:get_i64(T, count) + atto_actors:value(T));
counter(T = #{type := <<"Get">>}) -> atto_actors:reply(T, <<"Value">>, atto_actors:get_i64(T, count));
counter(T = #{type := <<"Boom">>}) -> atto_actors:reply(T, <<"Value">>, -1), error(guest_bug).

i64({_, _, P}) -> atto_actors:decode(<<"i64">>, P).

drain(Rt, Acc) ->
    case atto_actors:recv(Rt) of
        idle -> Acc;
        {S, _, _} = M -> drain(Rt, Acc#{S => i64(M)})
    end.

roundtrip_and_isolation_test() ->
    Rt0 = atto_actors:new(),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"a">>, counter_proto(), fun counter/1),
    {B, Rt2} = atto_actors:spawn(Rt1, <<"b">>, counter_proto(), fun counter/1),
    atto_actors:send(Rt2, A, <<"Inc">>, 40), atto_actors:send(Rt2, A, <<"Inc">>, 2),
    atto_actors:send(Rt2, B, <<"Inc">>, 1000),
    atto_actors:send(Rt2, A, <<"Get">>, undefined), atto_actors:send(Rt2, B, <<"Get">>, undefined),
    {5, Rt3} = atto_actors:run(Rt2),
    ?assertEqual(#{A => 42, B => 1000}, drain(Rt3, #{})),
    atto_actors:close(Rt3).

neutral_type_contract_test() ->
    Rt0 = atto_actors:new(),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"a">>, counter_proto(), fun counter/1),
    ?assertError({atto, protocol, _}, atto_actors:send_raw(Rt1, A, <<"Nope">>, <<>>)),
    ?assertError({atto, payload, _}, atto_actors:send_raw(Rt1, A, <<"Inc">>, <<1, 2>>)),
    {F, Rt2} = atto_actors:spawn(Rt1, <<"f">>, atto_actors:protocol(#{receives => #{'Flag' => bool}}), fun(_) -> ok end),
    ?assertError({atto, payload, _}, atto_actors:send_raw(Rt2, F, <<"Flag">>, <<2>>)),
    atto_actors:close(Rt2).

guest_fault_isolated_test() ->
    Rt0 = atto_actors:new(),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"a">>, counter_proto(), fun counter/1),
    #{reserved := Before} = atto_actors:stats(Rt1),
    atto_actors:send(Rt1, A, <<"Boom">>, undefined),
    {1, Rt2} = atto_actors:run(Rt1),
    ?assertEqual(failed, atto_actors:state(Rt2, A)),
    ?assertEqual(idle, atto_actors:recv(Rt2)),
    ?assertMatch(#{reserved := R} when R =:= Before - 65536, atto_actors:stats(Rt2)),
    ?assertEqual([{A, failed, guest_fault}], atto_actors:controls(Rt2)),
    atto_actors:close(Rt2).

admission_test() ->
    Rt0 = atto_actors:new(<<"beam">>, 100000),
    {_, Rt1} = atto_actors:spawn(Rt0, <<"a">>, counter_proto(), fun counter/1, 80000),
    ?assertError({atto, admission, _}, atto_actors:spawn(Rt1, <<"b">>, counter_proto(), fun counter/1, 80000)),
    atto_actors:close(Rt1).

wake_ticket_from_process_test() ->
    Rt0 = atto_actors:new(),
    Self = self(),
    P = atto_actors:protocol(#{receives => #{'Start' => unit, 'Done' => i64}, sends => #{'Value' => i64}}),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"w">>, P, fun
        (T = #{type := <<"Start">>}) -> Self ! {ticket, atto_actors:ticket(T)};
        (T) -> atto_actors:send(T, 0, <<"Value">>, atto_actors:value(T) * 2)
    end),
    atto_actors:send(Rt1, A, <<"Start">>, undefined),
    {1, Rt2} = atto_actors:run(Rt1),
    Ticket = receive {ticket, K} -> K after 1000 -> error(no_ticket) end,
    {Pid, Ref} = erlang:spawn_monitor(fun() -> ok = atto_actors:wake(Ticket, <<"Done">>, 21) end),
    receive {'DOWN', Ref, process, Pid, normal} -> ok after 1000 -> error(waker) end,
    ?assertError({atto, ticket, _}, atto_actors:wake(Ticket, <<"Done">>, 1)),
    {1, Rt3} = atto_actors:run(Rt2),
    ?assertEqual(42, i64(atto_actors:recv(Rt3))),
    atto_actors:close(Rt3).

hot_upgrade_with_rollback_test() ->
    Rt0 = atto_actors:new(),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"a">>, counter_proto(), fun counter/1),
    atto_actors:send(Rt1, A, <<"Inc">>, 5),
    {1, Rt2} = atto_actors:run(Rt1),
    V2 = fun() -> atto_actors:protocol(#{receives => #{'Get' => unit}, sends => #{'Value' => f64}, state => 2,
                                         fields => #{count => {i64, 0}, avg => {f64, 8}}}) end,
    Rt3 = atto_actors:upgrade(Rt2, A, V2(), fun(T) -> atto_actors:set_i64(T, count, 999), error(migration_bug) end),
    {1, Rt4} = atto_actors:run(Rt3),
    atto_actors:send(Rt4, A, <<"Get">>, undefined),
    {1, Rt5} = atto_actors:run(Rt4),
    ?assertEqual(5, i64(atto_actors:recv(Rt5))),
    Rt6 = atto_actors:upgrade(Rt5, A, V2(), fun(T) ->
        case atto_actors:is_migration(T) of
            true -> atto_actors:set_f64(T, avg, atto_actors:get_i64(T, count) / 2);
            false -> atto_actors:reply(T, <<"Value">>, atto_actors:get_f64(T, avg))
        end
    end),
    {1, Rt7} = atto_actors:run(Rt6),
    atto_actors:send(Rt7, A, <<"Get">>, undefined),
    {1, Rt8} = atto_actors:run(Rt7),
    {_, _, P} = atto_actors:recv(Rt8),
    ?assertEqual(2.5, atto_actors:decode(<<"f64">>, P)),
    ?assertEqual([rolled_back, upgraded], [K || {_, K, _} <- atto_actors:controls(Rt8)]),
    atto_actors:close(Rt8).

old_mail_finishes_on_the_old_handler_test() ->
    {A, Rt1} = atto_actors:spawn(atto_actors:new(), <<"a">>, counter_proto(), fun counter/1),
    [atto_actors:send(Rt1, A, T, V) || {T, V} <- [{<<"Inc">>, 5}, {<<"Get">>, undefined}, {<<"Inc">>, 2}, {<<"Get">>, undefined}]],
    V2 = atto_actors:protocol(#{receives => #{'Get' => unit}, sends => #{'Value' => f64}, state => 2,
                                fields => #{count => {i64, 0}, half => {f64, 8}}}),
    Rt2 = atto_actors:upgrade(Rt1, A, V2, fun(T) ->    % V2 cannot read Inc
        case atto_actors:is_migration(T) of
            true -> atto_actors:set_f64(T, half, atto_actors:get_i64(T, count) / 2);
            false -> atto_actors:reply(T, <<"Value">>, atto_actors:get_f64(T, half))
        end
    end),
    ?assertError({atto, protocol, _}, atto_actors:send(Rt2, A, <<"Inc">>, 1)),
    {5, Rt3} = atto_actors:run(Rt2),
    ?assertEqual(5, i64(atto_actors:recv(Rt3))),       % before the last Inc: old handler
    {_, _, P} = atto_actors:recv(Rt3),
    ?assertEqual(3.5, atto_actors:decode(<<"f64">>, P)), % behind it: new handler
    ?assertEqual([upgraded], [K || {_, K, _} <- atto_actors:controls(Rt3)]),
    atto_actors:close(Rt3).

upgrade_that_waits_too_long_test() ->
    {A, Rt1} = atto_actors:spawn(atto_actors:new(), <<"a">>, counter_proto(), fun counter/1),
    V2 = atto_actors:protocol(#{receives => #{'Get' => unit}, sends => #{'Value' => f64}, state => 2}),
    atto_actors:send(Rt1, A, <<"Inc">>, 5),
    Rt2 = atto_actors:upgrade(Rt1, A, V2, fun(_) -> error(given_up) end),
    ok = atto_actors:upgrade_limit(Rt2, A, 60000),
    ?assertError({atto, protocol, _}, atto_actors:send(Rt2, A, <<"Inc">>, 1)), % it still waits
    ok = atto_actors:upgrade_limit(Rt2, A, 0),
    ?assertEqual([{A, rolled_back, timeout}], atto_actors:controls(Rt2)),
    ?assertError({atto, state, _}, atto_actors:upgrade_limit(Rt2, A, 0)),
    atto_actors:send(Rt2, A, <<"Inc">>, 2),
    atto_actors:send(Rt2, A, <<"Get">>, undefined),
    {3, Rt3} = atto_actors:run(Rt2),
    ?assertEqual(7, i64(atto_actors:recv(Rt3))),       % no mail was lost
    Rt4 = atto_actors:upgrade(Rt3, A, V2, fun(_) -> ok end),
    {1, Rt5} = atto_actors:run(Rt4),
    ?assertEqual([{A, upgraded, 2}], atto_actors:controls(Rt5)),
    atto_actors:close(Rt5).

old_handler_answers_what_it_was_asked_test() ->
    Proto = fun(Kind, Version) ->
        atto_actors:protocol(#{receives => #{'Get' => unit}, sends => #{'Value' => Kind},
                               answers => #{'Get' => 'Value'}, state => Version})
    end,
    {A, Rt1} = atto_actors:spawn(atto_actors:new(), <<"a">>, Proto(i64, 1),
                                 fun(T) -> atto_actors:reply(T, <<"Value">>, 5) end),
    Asked = atto_actors:ask(Rt1, A, <<"Get">>, undefined),
    Rt2 = atto_actors:upgrade(Rt1, A, Proto(f64, 2), fun(T) ->
        case atto_actors:is_migration(T) of
            true -> ok;
            false -> atto_actors:reply(T, <<"Value">>, 2.5)
        end
    end),
    ?assertError({atto, protocol, _}, atto_actors:ask(Rt2, A, <<"Get">>, undefined)), % its answer is changing
    {_, Rt3} = atto_actors:run(Rt2),
    ?assertEqual({ok, <<"Value">>, 5}, atto_actors:ask_poll(Rt3, Asked)),  % i64, though the actor now sends f64
    {{<<"Value">>, V}, Rt4} = atto_actors:call(Rt3, A, <<"Get">>, undefined),
    ?assertEqual(2.5, V),
    atto_actors:close(Rt4).

actor_description_test() ->
    Rt0 = atto_actors:new(),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"counter">>, counter_proto(), fun counter/1),
    J = atto_actors:abi_json(Rt1, A),
    ?assertNotEqual(nomatch, binary:match(J, <<"\"substrate\":\"beam\"">>)),
    ?assertNotEqual(nomatch, binary:match(J, <<"\"guest_language\":\"erlang\"">>)),
    atto_actors:close(Rt1).

%% ---- merged from PR #1: echo over request/reply with structured values, lifecycle ----

echo_call_with_structured_values_test() ->
    Rt0 = atto_actors:new(),
    P = atto_actors:protocol(#{receives => #{'Echo' => value, 'Ignore' => unit}, sends => #{'Echoed' => value}}),
    {E, Rt1} = atto_actors:spawn(Rt0, <<"echo">>, P, fun
        (T = #{type := <<"Echo">>}) -> atto_actors:reply(T, <<"Echoed">>, #{<<"echoed">> => atto_actors:value(T)});
        (_) -> ok
    end),
    Msg = #{<<"z">> => [1, 2.5, <<"three">>, null, true, {bytes, <<0, 255>>}], <<"a">> => {actor, E},
            <<"nested">> => #{<<"k">> => #{}}},
    {{<<"Echoed">>, Got}, Rt2} = atto_actors:call(Rt1, E, <<"Echo">>, Msg),
    ?assertEqual(#{<<"echoed">> => Msg}, Got),
    ?assertEqual(atto_actors:encode_value(#{b => 1, a => 2}), atto_actors:encode_value(#{<<"a">> => 2, <<"b">> => 1})),
    ?assertError({atto, no_reply, _}, atto_actors:call(Rt2, E, <<"Ignore">>, undefined)),
    ?assertError({atto, payload, _}, atto_actors:send_raw(Rt2, E, <<"Echo">>, <<7, 2, 0, 0, 0>>)),
    atto_actors:close(Rt2).

lifecycle_start_and_stop_test() ->
    Rt0 = atto_actors:new(),
    P = atto_actors:protocol(#{receives => #{'Get' => unit}, sends => #{'Value' => i64, 'Bye' => i64},
                               fields => #{n => {i64, 0}}, on_start => i64, on_stop => true}),
    {A, Rt1} = atto_actors:spawn(Rt0, <<"life">>, P, fun(T) ->
        case {atto_actors:is_start(T), atto_actors:is_stop(T)} of
            {true, _} -> atto_actors:set_i64(T, n, atto_actors:value(T));
            {_, true} -> atto_actors:send(T, 0, <<"Bye">>, atto_actors:get_i64(T, n));
            _ -> atto_actors:reply(T, <<"Value">>, atto_actors:get_i64(T, n))
        end
    end, 4096, 7),
    {{<<"Value">>, 7}, Rt2} = atto_actors:call(Rt1, A, <<"Get">>, undefined),
    atto_actors:stop(Rt2, A),
    {1, Rt3} = atto_actors:run(Rt2),
    {A, <<"Bye">>, Payload} = atto_actors:recv(Rt3),
    ?assertEqual(7, atto_actors:decode(<<"i64">>, Payload)),
    ?assertEqual(stopped, atto_actors:state(Rt3, A)),
    atto_actors:close(Rt3).
