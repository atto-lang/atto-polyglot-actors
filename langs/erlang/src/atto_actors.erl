%% Erlang binding for the atto actor host ABI (src/include/atto/actor.h).
%%
%% Functional API: a runtime is a map threaded through calls. Handlers are
%% fun((Turn) -> any()); a handler that raises/throws/exits ends its turn with
%% ATTO_E_GUEST_FAULT. Errors from the ABI raise {atto, Status, What}.
%%
%% Note the two actor systems: an atto actor runs *turns* pulled by whichever
%% Erlang process calls run/1. It is not a BEAM process, and BEAM links/monitors
%% do not apply to it; supervision is the CONTROL queue (controls/1).
-module(atto_actors).

-compile({no_auto_import, [spawn/4]}).

-export([new/0, new/2, close/1, protocol/1, spawn/4, spawn/5, upgrade/4,
         send/4, send_raw/4, stop/2, state/2, run_once/1, run/1, recv/1, controls/1,
         stats/1, abi_json/2, encode/2, decode/2,
         value/1, is_migration/1, reply/3, get_i64/2, set_i64/3,
         get_f64/2, set_f64/3, get_bool/2, set_bool/3, ticket/1, wake/3, ticket_cancel/1]).
-export([status/1]).

-define(ABI_MAJOR, 1).
-define(OK, 0).
-define(GUEST_FAULT, -15).
-define(BUFFER, -12).

status(0) -> ok; status(1) -> idle; status(-1) -> invalid_arg; status(-2) -> abi_mismatch;
status(-3) -> no_such_actor; status(-4) -> stale; status(-5) -> not_in_turn; status(-6) -> protocol;
status(-7) -> payload; status(-8) -> budget; status(-9) -> admission; status(-10) -> bounds;
status(-11) -> mailbox_full; status(-12) -> buffer; status(-13) -> ticket; status(-14) -> state;
status(-15) -> guest_fault; status(-16) -> no_memory; status(S) -> S.

check(ok, _) -> ok;
check({ok, V}, _) -> V;
check({error, St}, What) -> erlang:error({atto, status(St), What}).

%% ---- codecs (ffi-boundary v1 canonical interchange) ----------------------------

encode(undefined, V) when is_binary(V) -> V;   % undeclared: the core rejects it
encode(undefined, _) -> <<>>;
encode(<<"unit">>, _) -> <<>>;
encode(<<"bool">>, true) -> <<1>>;
encode(<<"bool">>, false) -> <<0>>;
encode(<<"i64">>, V) -> <<V:64/little-signed-integer>>;
encode(<<"f64">>, V) -> <<(float(V)):64/little-float>>;
encode(<<"utf8">>, V) -> unicode:characters_to_binary(V);
encode(<<"bytes">>, V) -> iolist_to_binary(V).

decode(<<"unit">>, _) -> undefined;
decode(<<"bool">>, <<B>>) -> B =:= 1;
decode(<<"i64">>, <<V:64/little-signed-integer>>) -> V;
decode(<<"f64">>, <<V:64/little-float>>) -> V;
decode(<<"utf8">>, B) -> unicode:characters_to_list(B);
decode(_, B) -> B.

%% ---- protocol --------------------------------------------------------------------

%% protocol(#{receives => #{Type => Kind}, sends => ..., state => N, fields => #{Name => {Kind, Off}}})
protocol(Spec) ->
    P = check(atto_actors_nif:protocol_create(), protocol_create),
    Bin = fun(X) when is_atom(X) -> atom_to_binary(X, utf8); (X) -> iolist_to_binary(X) end,
    Norm = fun(M) -> maps:from_list([{Bin(K), Bin(V)} || {K, V} <- maps:to_list(M)]) end,
    Rec = Norm(maps:get(receives, Spec, #{})),
    Snd = Norm(maps:get(sends, Spec, #{})),
    [check(atto_actors_nif:protocol_receives(P, T, K), {receives, T}) || {T, K} <- lists:sort(maps:to_list(Rec))],
    [check(atto_actors_nif:protocol_sends(P, T, K), {sends, T}) || {T, K} <- lists:sort(maps:to_list(Snd))],
    check(atto_actors_nif:protocol_state(P, maps:get(state, Spec, 1)), state),
    Fields = maps:from_list([{Bin(N), {Bin(K), O}} || {N, {K, O}} <- maps:to_list(maps:get(fields, Spec, #{}))]),
    [check(atto_actors_nif:protocol_field(P, N, K, O), {field, N}) || {N, {K, O}} <- lists:sort(maps:to_list(Fields))],
    #{ptr => P, receives => Rec, sends => Snd, fields => maps:map(fun(_, {_, O}) -> O end, Fields)}.

%% ---- runtime ---------------------------------------------------------------------

new() -> new(<<"beam">>, 64 bsl 20).
new(Substrate, TenantBudget) ->
    S = check(atto_actors_nif:system_create(?ABI_MAJOR, Substrate, TenantBudget), system_create),
    #{sys => S, actors => #{}, previous => #{}}.

close(#{sys := S}) -> atto_actors_nif:system_destroy(S).

spawn(Rt, Name, Proto, Handler) -> spawn(Rt, Name, Proto, Handler, 64 bsl 10).
spawn(Rt = #{sys := S, actors := A}, Name, Proto = #{ptr := P}, Handler, MaxHeap) ->
    Id = check(atto_actors_nif:actor_spawn(S, Name, P, MaxHeap, 0), {spawn, Name}),
    {Id, Rt#{actors := A#{Id => {Handler, Proto}}}}.

%% Hot upgrade: Handler gets the MIGRATE turn first; on failure the core restores
%% the heap and run_once/1 restores the previous handler/protocol.
upgrade(Rt = #{sys := S, actors := A, previous := Pv}, Id, Proto = #{ptr := P}, Handler) ->
    check(atto_actors_nif:actor_upgrade(S, Id, P), upgrade),
    Rt#{actors := A#{Id => {Handler, Proto}}, previous := Pv#{Id => maps:get(Id, A)}}.

send(#{sys := S, actors := A}, To, Type, Value) ->
    Kind = case maps:find(To, A) of
               {ok, {_, #{receives := R}}} -> maps:get(iolist_to_binary(Type), R, undefined);
               error -> undefined
           end,
    check(atto_actors_nif:send(S, To, Type, encode(Kind, Value)), {send, Type});
%% In-turn send (Turn map as first argument).
send(T = #{t := _}, To, Type, Value) -> turn_send(T, To, Type, Value).

send_raw(#{sys := S}, To, Type, Bytes) -> check(atto_actors_nif:send(S, To, Type, Bytes), {send, Type}).
stop(#{sys := S}, Id) -> check(atto_actors_nif:actor_stop(S, Id), stop).
state(#{sys := S}, Id) ->
    case check(atto_actors_nif:actor_state(S, Id), state) of 1 -> running; 2 -> failed; 3 -> stopped end.

%% Returns {true, Rt} after running one turn, {false, Rt} when idle.
run_once(Rt = #{sys := S, actors := A, previous := Pv}) ->
    case atto_actors_nif:next_turn(S) of
        idle -> {false, Rt};
        {error, _} = E -> check(E, next_turn);
        {ok, T} ->
            {ok, Self, Sender, Kind, Type, Payload} = atto_actors_nif:turn_open(S, T),
            {Handler, Proto} = maps:get(Self, A),
            Turn = #{sys => S, t => T, self => Self, sender => Sender, kind => Kind,
                     type => Type, payload => Payload, protocol => Proto},
            Outcome = try Handler(Turn), ?OK catch _:_ -> ?GUEST_FAULT end,
            check(atto_actors_nif:turn_end(S, T, Outcome), turn_end),
            Rt1 = case {Kind, maps:take(Self, Pv)} of
                      {1, {Prev, Pv1}} when Outcome =/= ?OK -> Rt#{actors := A#{Self => Prev}, previous := Pv1};
                      {1, {_, Pv1}} -> Rt#{previous := Pv1};
                      _ -> Rt
                  end,
            {true, Rt1}
    end.

%% Runs until idle: {TurnsRun, Rt}.
run(Rt) -> run(Rt, 0).
run(Rt, N) ->
    case run_once(Rt) of
        {true, Rt1} -> run(Rt1, N + 1);
        {false, Rt1} -> {N, Rt1}
    end.

%% {Sender, Type, Payload} | idle
recv(#{sys := S}) ->
    case atto_actors_nif:host_recv(S) of
        idle -> idle;
        {ok, Sender, Type, Payload} -> {Sender, Type, Payload};
        E -> check(E, host_recv)
    end.

controls(#{sys := S}) -> controls(S, []).
controls(S, Acc) ->
    case atto_actors_nif:next_control(S) of
        {ok, A, K, D} -> controls(S, [{A, control_kind(K), status(D)} | Acc]);
        _ -> lists:reverse(Acc)
    end.
control_kind(1) -> failed; control_kind(2) -> stopped; control_kind(3) -> dead_letter;
control_kind(4) -> upgraded; control_kind(5) -> rolled_back.

stats(#{sys := S}) ->
    case atto_actors_nif:system_stats(S) of
        {ok, R, C, L} -> #{reserved => R, committed => C, live => L};
        E -> check(E, stats)
    end.

abi_json(#{sys := S}, Id) -> check(atto_actors_nif:actor_abi_json(S, Id), abi_json).

%% ---- turn ------------------------------------------------------------------------

is_migration(#{kind := K}) -> K =:= 1.

value(T = #{type := Type, payload := P, protocol := #{receives := R}}) ->
    Kind = case is_migration(T) of true -> <<"i64">>; false -> maps:get(Type, R) end,
    decode(Kind, P).

turn_send(#{sys := S, t := T, protocol := #{sends := Snd}}, To, Type, Value) ->
    Kind = maps:get(iolist_to_binary(Type), Snd, undefined),
    check(atto_actors_nif:turn_send(S, T, To, Type, encode(Kind, Value)), {turn_send, Type}).

reply(T = #{sender := Sender}, Type, Value) -> turn_send(T, Sender, Type, Value).

off(#{protocol := #{fields := F}}, Field) -> maps:get(iolist_to_binary(Field), F).
get_i64(T = #{sys := S, t := Tid}, F) -> check(atto_actors_nif:heap_get(S, Tid, off(T, F), 0), heap_get_i64).
set_i64(T = #{sys := S, t := Tid}, F, V) -> check(atto_actors_nif:heap_set(S, Tid, off(T, F), 0, V), heap_set_i64).
get_f64(T = #{sys := S, t := Tid}, F) -> check(atto_actors_nif:heap_get(S, Tid, off(T, F), 1), heap_get_f64).
set_f64(T = #{sys := S, t := Tid}, F, V) -> check(atto_actors_nif:heap_set(S, Tid, off(T, F), 1, V), heap_set_f64).
get_bool(T = #{sys := S, t := Tid}, F) -> check(atto_actors_nif:heap_get(S, Tid, off(T, F), 2), heap_get_bool).
set_bool(T = #{sys := S, t := Tid}, F, V) -> check(atto_actors_nif:heap_set(S, Tid, off(T, F), 2, V), heap_set_bool).

%% One-shot wake ticket; wake/3 may be called from any Erlang process.
ticket(#{sys := S, t := Tid, protocol := #{receives := R}}) ->
    #{sys => S, id => check(atto_actors_nif:turn_ticket(S, Tid), turn_ticket), receives => R}.
wake(#{sys := S, id := Id, receives := R}, Type, Value) ->
    Kind = maps:get(iolist_to_binary(Type), R, undefined),
    check(atto_actors_nif:wake(S, Id, Type, encode(Kind, Value)), {wake, Type}).
ticket_cancel(#{sys := S, id := Id}) -> check(atto_actors_nif:ticket_cancel(S, Id), ticket_cancel).
