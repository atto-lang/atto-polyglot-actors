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

-export([new/0, new/2, close/1, protocol/1, spawn/4, spawn/5, spawn/6, upgrade/4, upgrade_limit/3,
         ask/4, ask_poll/2, ask_cancel/1, ask_cancel/2, call/4, encode_value/1, decode_value/1,
         is_start/1, is_stop/1,
         send/4, send_raw/4, stop/2, state/2, run_once/1, run/1, recv/1, controls/1,
         stats/1, abi_json/2, encode/2, decode/2,
         value/1, is_migration/1, reply/3, get_i64/2, set_i64/3,
         get_f64/2, set_f64/3, get_bool/2, set_bool/3, ticket/1, wake/3, ticket_cancel/1]).
-export([status/1]).
-export([load_image/2, load_image/3, spawn_native/3, spawn_native/4, publish/3]).

-define(ABI_MAJOR, 1).
-define(OK, 0).
-define(GUEST_FAULT, -15).
-define(BUFFER, -12).

status(0) -> ok; status(1) -> idle; status(-1) -> invalid_arg; status(-2) -> abi_mismatch;
status(-3) -> no_such_actor; status(-4) -> stale; status(-5) -> not_in_turn; status(-6) -> protocol;
status(-7) -> payload; status(-8) -> budget; status(-9) -> admission; status(-10) -> bounds;
status(-11) -> mailbox_full; status(-12) -> buffer; status(-13) -> ticket; status(-14) -> state;
status(-15) -> guest_fault; status(-16) -> no_memory; status(-17) -> no_reply; status(-18) -> timeout;
status(S) -> S.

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
encode(<<"bytes">>, V) -> iolist_to_binary(V);
encode(<<"value">>, V) -> encode_value(V).

decode(<<"unit">>, _) -> undefined;
decode(<<"bool">>, <<B>>) -> B =:= 1;
decode(<<"i64">>, <<V:64/little-signed-integer>>) -> V;
decode(<<"f64">>, <<V:64/little-float>>) -> V;
decode(<<"utf8">>, B) -> unicode:characters_to_list(B);
decode(<<"value">>, B) -> decode_value(B);
decode(_, B) -> B.

%% ---- structured values ("value" kind; canonical encoding in actor.h) --------------
%% Erlang mapping: null, true/false, integer (i64), float (f64), binary (UTF-8 str),
%% {bytes, Binary}, list, map with binary/atom keys (decoded with binary keys),
%% {actor, Id}. Charlists are lists of integers; pass binaries for strings.

encode_value(V) -> iolist_to_binary(ev(V)).

ev(null) -> <<0>>;
ev(true) -> <<1, 1>>;
ev(false) -> <<1, 0>>;
ev(I) when is_integer(I), I >= -(1 bsl 63), I < (1 bsl 63) -> <<2, I:64/little-signed>>;
ev(F) when is_float(F) -> <<3, F:64/little-float>>;
ev(B) when is_binary(B) -> [<<4, (byte_size(B)):32/little>>, B];
ev({bytes, B}) -> [<<5, (byte_size(B)):32/little>>, B];
ev({actor, Id}) -> <<8, Id:64/little-unsigned>>;
ev(L) when is_list(L) -> [<<6, (length(L)):32/little>> | [ev(X) || X <- L]];
ev(M) when is_map(M) ->
    Key = fun(K) when is_atom(K) -> atom_to_binary(K, utf8); (K) when is_binary(K) -> K end,
    Pairs = lists:sort([{Key(K), X} || {K, X} <- maps:to_list(M)]),   % binaries sort bytewise
    [<<7, (length(Pairs)):32/little>> | [[<<(byte_size(K)):32/little>>, K, ev(X)] || {K, X} <- Pairs]];
ev(Other) -> erlang:error({atto, cannot_encode, Other}).

%% Validates with the core, then decodes.
decode_value(B) ->
    check(atto_actors_nif:value_validate(B), value),
    {V, <<>>} = dv(B),
    V.

dv(<<0, R/binary>>) -> {null, R};
dv(<<1, B, R/binary>>) -> {B =:= 1, R};
dv(<<2, I:64/little-signed, R/binary>>) -> {I, R};
dv(<<3, F:64/little-float, R/binary>>) -> {F, R};
dv(<<8, Id:64/little-unsigned, R/binary>>) -> {{actor, Id}, R};
dv(<<4, N:32/little, S:N/binary, R/binary>>) -> {S, R};
dv(<<5, N:32/little, S:N/binary, R/binary>>) -> {{bytes, S}, R};
dv(<<6, N:32/little, R/binary>>) -> dv_list(N, R, []);
dv(<<7, N:32/little, R/binary>>) -> dv_map(N, R, #{}).
dv_list(0, R, Acc) -> {lists:reverse(Acc), R};
dv_list(N, R, Acc) -> {V, R1} = dv(R), dv_list(N - 1, R1, [V | Acc]).
dv_map(0, R, Acc) -> {Acc, R};
dv_map(N, <<KL:32/little, K:KL/binary, R/binary>>, Acc) -> {V, R1} = dv(R), dv_map(N - 1, R1, Acc#{K => V}).

%% ---- protocol --------------------------------------------------------------------

%% protocol(#{receives => #{Type => Kind}, sends => ..., state => N, fields => #{Name => {Kind, Off}}})
%% answers => #{Request => Answer | [Answer]} declares the possible answers of a request. A reply of
%% another type is refused, and an upgrade that changes the answers lets the old handler finish the
%% requests it was sent.
protocol(Spec) ->
    P = check(atto_actors_nif:protocol_create(), protocol_create),
    Bin = fun(X) when is_atom(X) -> atom_to_binary(X, utf8); (X) -> iolist_to_binary(X) end,
    Norm = fun(M) -> maps:from_list([{Bin(K), Bin(V)} || {K, V} <- maps:to_list(M)]) end,
    Rec = Norm(maps:get(receives, Spec, #{})),
    Snd = Norm(maps:get(sends, Spec, #{})),
    [check(atto_actors_nif:protocol_receives(P, T, K), {receives, T}) || {T, K} <- lists:sort(maps:to_list(Rec))],
    [check(atto_actors_nif:protocol_sends(P, T, K), {sends, T}) || {T, K} <- lists:sort(maps:to_list(Snd))],
    Types = fun([C | _] = Str) when is_integer(C) -> [Str]; (L) when is_list(L) -> L; (X) -> [X] end,
    [check(atto_actors_nif:protocol_answers(P, Bin(R), Bin(T)), {answers, R, T})
     || {R, Ts} <- lists:sort(maps:to_list(maps:get(answers, Spec, #{}))), T <- Types(Ts)],
    check(atto_actors_nif:protocol_state(P, maps:get(state, Spec, 1)), state),
    Fields = maps:from_list([{Bin(N), {Bin(K), O}} || {N, {K, O}} <- maps:to_list(maps:get(fields, Spec, #{}))]),
    [check(atto_actors_nif:protocol_field(P, N, K, O), {field, N}) || {N, {K, O}} <- lists:sort(maps:to_list(Fields))],
    %% on_start => Kind: first turn is START with the spawn init; on_stop => true: stop/2 runs a STOP turn.
    Start = case maps:find(on_start, Spec) of
                {ok, SK} -> check(atto_actors_nif:protocol_on_start(P, Bin(SK)), on_start), Bin(SK);
                error -> undefined
            end,
    case maps:get(on_stop, Spec, false) of
        true -> check(atto_actors_nif:protocol_on_stop(P), on_stop);
        false -> ok
    end,
    #{ptr => P, receives => Rec, sends => Snd, start => Start,
      fields => maps:map(fun(_, {_, O}) -> O end, Fields)}.

%% ---- runtime ---------------------------------------------------------------------

new() -> new(<<"beam">>, 64 bsl 20).
new(Substrate, TenantBudget) ->
    S = check(atto_actors_nif:system_create(?ABI_MAJOR, Substrate, TenantBudget), system_create),
    #{sys => S, actors => #{}, pending => #{}}.  % pending: waits for its MIGRATE turn

close(#{sys := S}) -> atto_actors_nif:system_destroy(S).

spawn(Rt, Name, Proto, Handler) -> spawn(Rt, Name, Proto, Handler, 64 bsl 10).
spawn(Rt, Name, Proto, Handler, MaxHeap) -> spawn(Rt, Name, Proto, Handler, MaxHeap, undefined).
%% Init is the START payload when the protocol declares on_start.
spawn(Rt = #{sys := S, actors := A}, Name, Proto = #{ptr := P}, Handler, MaxHeap, Init) ->
    InitBin = case maps:get(start, Proto, undefined) of undefined -> <<>>; K -> encode(K, Init) end,
    Id = check(atto_actors_nif:actor_spawn(S, Name, P, InitBin, MaxHeap, 0), {spawn, Name}),
    {Id, Rt#{actors := A#{Id => {Handler, Proto}}}}.

%% Hot upgrade. The old handler first finishes mail that only the old protocol can read.
%% Then Handler gets the MIGRATE turn and all later mail. Until then, a send that only one
%% of the two protocols can read fails. If the MIGRATE turn fails, the core restores the
%% heap and the old handler/protocol stay.
upgrade(#{actors := A}, Id, _, _) when element(1, map_get(Id, A)) =:= native ->
    erlang:error({atto, state, {upgrade, use_publish}});
upgrade(Rt = #{sys := S, pending := Pd}, Id, Proto = #{ptr := P}, Handler) ->
    check(atto_actors_nif:actor_upgrade(S, Id, P), upgrade),
    Rt#{pending := Pd#{Id => {Handler, Proto}}}.

%% Roll a waiting upgrade back if its MIGRATE turn has not started in WaitMs from now, or at once
%% for 0. The old handler keeps all mail, and controls/1 reports {Id, rolled_back, timeout}.
%% Fails with state if no upgrade waits.
upgrade_limit(#{sys := S}, Id, WaitMs) -> check(atto_actors_nif:actor_upgrade_limit(S, Id, WaitMs), upgrade_limit).

%% ---- compiled Atto actors ----------------------------------------------------------

%% One actor compiled by atto-source.llvm or atto-source.cranelift and linked with
%% native_image_stub.c. Options: sha256 (hex or 32 bytes) refuses any other file before
%% its code runs; manifest is the path of a file the compiler wrote next to the image.
%% Either kind gives the real field names, and an .attoabi also says whether it replies. A file that cannot be read raises {Reason, Path}.
%% Native code is trusted: a crash in it takes the whole BEAM down.
load_image(Path, ActorType) -> load_image(Path, ActorType, #{}).
load_image(Path, ActorType, Opts) ->
    Digest = digest(iolist_to_binary(maps:get(sha256, Opts, <<>>))),
    case file:open(Path, [read, raw]) of
        {ok, F} -> file:close(F);
        {error, Reason} -> erlang:error({Reason, Path})
    end,
    Image = check(atto_actors_nif:native_image_load(unicode:characters_to_binary(Path), Digest, ActorType),
                  {load_image, Path}),
    case maps:find(manifest, Opts) of
        error -> ok;
        {ok, M} ->
            case file:read_file(M) of
                {ok, Text} -> check(atto_actors_nif:native_image_describe(Image, Text), {manifest, M});
                {error, Why} -> erlang:error({Why, M})
            end
    end,
    Image.

digest(<<>>) -> <<>>;
digest(B) when byte_size(B) =:= 32 -> B;
digest(B) when byte_size(B) =:= 64 -> << <<(binary_to_integer(H, 16))>> || <<H:2/binary>> <= B >>;
digest(_) -> erlang:error(badarg).

%% Run a compiled actor: {Id, Rt}. It takes integer messages of type message and answers
%% with integers of type reply. An image loaded with its .attoabi file knows whether it
%% replies; reply is then Reply unless named. Without that file, leave reply out if it
%% never sends: a call then raises no_reply instead of returning a made-up 0. More options: max_heap, mailbox.
spawn_native(Rt, Name, Image) -> spawn_native(Rt, Name, Image, #{}).
spawn_native(Rt = #{sys := S, actors := A}, Name, Image, Opts) ->
    Message = iolist_to_binary(maps:get(message, Opts, <<"Message">>)),
    Reply = iolist_to_binary(maps:get(reply, Opts, <<>>)),
    Id = check(atto_actors_nif:native_spawn(S, Image, Name, Message, Reply, maps:get(max_heap, Opts, 64 bsl 10),
                                            maps:get(mailbox, Opts, 0)), {spawn_native, Name}),
    Sends = #{case Reply of <<>> -> <<"Reply">>; _ -> Reply end => <<"i64">>},
    {Id, Rt#{actors := A#{Id => {native, #{receives => #{Message => <<"i64">>}, sends => Sends}}}}}.

%% Give a live compiled actor new code between two of its turns. State, mailbox and id
%% stay. Raises state if no rule can convert its state, or while an earlier migration
%% still waits. A failed migration keeps the old state and code.
publish(#{sys := S, actors := A}, Id, Image) ->
    case A of
        #{Id := {native, _}} -> check(atto_actors_nif:native_publish(S, Id, Image), publish);
        _ -> erlang:error({atto, no_such_actor, {publish, not_native}})
    end.

send(#{sys := S, actors := A}, To, Type, Value) ->
    Kind = case maps:find(To, A) of
               {ok, {_, #{receives := R}}} -> maps:get(iolist_to_binary(Type), R, undefined);
               error -> undefined
           end,
    check(atto_actors_nif:send(S, To, Type, encode(Kind, Value)), {send, Type});
%% In-turn send (Turn map as first argument).
send(T = #{t := _}, To, Type, Value) -> turn_send(T, To, Type, Value).

%% Request with a one-shot reply ticket. ask_poll/2: pending | {ok, Type, Value};
%% a non-OK outcome raises {atto, Outcome, ask}.
ask(#{sys := S, actors := A}, To, Type, Value) ->
    Kind = case maps:find(To, A) of
               {ok, {_, #{receives := R}}} -> maps:get(iolist_to_binary(Type), R, undefined);
               error -> undefined
           end,
    #{sys => S, id => check(atto_actors_nif:ask(S, To, Type, encode(Kind, Value)), {ask, Type})}.

ask_poll(_Rt, #{sys := S, id := Id}) ->
    case atto_actors_nif:ask_poll(S, Id) of
        pending -> pending;
        {ok, Type, Payload, Kind} -> {ok, Type, decode(Kind, Payload)}; % the kind it was sent as
        {ok, Outcome} -> erlang:error({atto, status(Outcome), ask});
        E -> check(E, ask_poll)
    end.

%% The two-argument API verifies the issuing runtime before cancellation.
ask_cancel(#{sys := S}, #{sys := S} = Ask) -> ask_cancel(Ask);
ask_cancel(_, _) -> erlang:error(badarg).

ask_cancel(#{sys := S, id := Id}) -> check(atto_actors_nif:ask_cancel(S, Id), ask_cancel).

%% ask/4 then run turns in this process until it settles: {{Type, Value}, Rt}.
call(Rt, To, Type, Value) -> call_loop(Rt, ask(Rt, To, Type, Value)).
call_loop(Rt, Ask) ->
    case ask_poll(Rt, Ask) of
        {ok, T, V} -> {{T, V}, Rt};
        pending ->
            case run_once(Rt) of
                {true, Rt1} -> call_loop(Rt1, Ask);
                {false, _} -> erlang:error({atto, state, call_idle})
            end
    end.

send_raw(#{sys := S}, To, Type, Bytes) -> check(atto_actors_nif:send(S, To, Type, Bytes), {send, Type}).
stop(#{sys := S}, Id) -> check(atto_actors_nif:actor_stop(S, Id), stop).
state(#{sys := S}, Id) ->
    case check(atto_actors_nif:actor_state(S, Id), state) of 1 -> running; 2 -> failed; 3 -> stopped end.

%% Returns {true, Rt} after running one turn, {false, Rt} when idle.
run_once(Rt = #{sys := S, actors := A}) ->
    case atto_actors_nif:next_turn(S) of
        idle -> {false, Rt};
        {error, _} = E -> check(E, next_turn);
        {ok, T} ->
            {ok, Self, Sender, Kind, Type, Payload} = atto_actors_nif:turn_open(S, T),
            run_turn(maps:get(Self, A), Rt, #{sys => S, t => T, self => Self, sender => Sender, kind => Kind,
                     type => Type, payload => Payload})
    end.

run_turn({native, _}, Rt, #{sys := S, t := T}) ->
    check(atto_actors_nif:native_run_turn(S, T), native_run_turn),
    {true, Rt};
run_turn(Current, Rt = #{actors := A, pending := Pd}, Turn = #{self := Self, kind := 1}) ->
    {Next, Pd1} = case maps:take(Self, Pd) of error -> {Current, Pd}; Taken -> Taken end,
    case run_handler(Next, Turn) of
        ?OK -> {true, Rt#{actors := A#{Self => Next}, pending := Pd1}};
        _ -> {true, Rt#{pending := Pd1}}
    end;
run_turn(Current, Rt, Turn) ->
    run_handler(Current, Turn),
    {true, Rt}.

run_handler({Handler, Proto}, Turn = #{sys := S, t := T}) ->
    Outcome = try Handler(Turn#{protocol => Proto}), ?OK catch _:_ -> ?GUEST_FAULT end,
    check(atto_actors_nif:turn_end(S, T, Outcome), turn_end),
    Outcome.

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
is_start(#{kind := K}) -> K =:= 2.
is_stop(#{kind := K}) -> K =:= 3.

value(#{kind := K, type := Type, payload := P, protocol := Proto = #{receives := R}}) ->
    Kind = case K of 1 -> <<"i64">>; 2 -> maps:get(start, Proto); 3 -> <<"unit">>; _ -> maps:get(Type, R) end,
    decode(Kind, P).

turn_send(#{sys := S, t := T, protocol := #{sends := Snd}}, To, Type, Value) ->
    Kind = maps:get(iolist_to_binary(Type), Snd, undefined),
    check(atto_actors_nif:turn_send(S, T, To, Type, encode(Kind, Value)), {turn_send, Type}).

%% Answers an ask (at most once), or sends back to the sender for ordinary mail.
reply(#{sys := S, t := T, protocol := #{sends := Snd}}, Type, Value) ->
    Kind = maps:get(iolist_to_binary(Type), Snd, undefined),
    check(atto_actors_nif:turn_reply(S, T, Type, encode(Kind, Value)), {turn_reply, Type}).

off(T, Field) when is_atom(Field) -> off(T, atom_to_binary(Field, utf8));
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
