%% Raw NIF stubs; see c_src/atto_actors_nif.c. Use atto_actors instead.
-module(atto_actors_nif).
-export([abi_version/0, system_create/3, system_destroy/1, system_stats/1,
         protocol_create/0, protocol_receives/3, protocol_sends/3, protocol_answers/3, protocol_state/2, protocol_field/4,
         actor_spawn/6, actor_stop/2, protocol_on_start/2, protocol_on_stop/1, value_validate/1,
         ask/4, ask_poll/2, ask_cancel/2, turn_reply/4, actor_state/2, actor_upgrade/3, actor_upgrade_limit/3, actor_abi_json/2,
         send/4, next_turn/1, turn_open/2, turn_send/5, turn_end/3, host_recv/1, next_control/1,
         heap_get/4, heap_set/5, turn_ticket/2, wake/4, ticket_cancel/2,
         native_image_load/3, native_image_describe/2, native_spawn/7, native_publish/3, native_run_turn/2]).
-on_load(init/0).

init() ->
    Dir = case os:getenv("ATTO_ERLANG_PRIV") of
              false -> case code:priv_dir(atto_actors) of
                           {error, _} -> filename:join([filename:dirname(code:which(?MODULE)), "..", "priv"]);
                           P -> P
                       end;
              D -> D
          end,
    erlang:load_nif(filename:join(Dir, "atto_actors_nif"), 0).

-define(NIF, erlang:nif_error(nif_not_loaded)).
abi_version() -> ?NIF.
system_create(_, _, _) -> ?NIF.
system_destroy(_) -> ?NIF.
system_stats(_) -> ?NIF.
protocol_create() -> ?NIF.
protocol_receives(_, _, _) -> ?NIF.
protocol_sends(_, _, _) -> ?NIF.
protocol_answers(_, _, _) -> ?NIF.
protocol_state(_, _) -> ?NIF.
protocol_field(_, _, _, _) -> ?NIF.
actor_spawn(_, _, _, _, _, _) -> ?NIF.
protocol_on_start(_, _) -> ?NIF.
protocol_on_stop(_) -> ?NIF.
value_validate(_) -> ?NIF.
ask(_, _, _, _) -> ?NIF.
ask_poll(_, _) -> ?NIF.
ask_cancel(_, _) -> ?NIF.
turn_reply(_, _, _, _) -> ?NIF.
actor_stop(_, _) -> ?NIF.
actor_state(_, _) -> ?NIF.
actor_upgrade(_, _, _) -> ?NIF.
actor_upgrade_limit(_, _, _) -> ?NIF.
actor_abi_json(_, _) -> ?NIF.
send(_, _, _, _) -> ?NIF.
next_turn(_) -> ?NIF.
turn_open(_, _) -> ?NIF.
turn_send(_, _, _, _, _) -> ?NIF.
turn_end(_, _, _) -> ?NIF.
host_recv(_) -> ?NIF.
next_control(_) -> ?NIF.
heap_get(_, _, _, _) -> ?NIF.
heap_set(_, _, _, _, _) -> ?NIF.
turn_ticket(_, _) -> ?NIF.
wake(_, _, _, _) -> ?NIF.
ticket_cancel(_, _) -> ?NIF.
native_image_load(_, _, _) -> ?NIF.
native_image_describe(_, _) -> ?NIF.
native_spawn(_, _, _, _, _, _, _) -> ?NIF.
native_publish(_, _, _) -> ?NIF.
native_run_turn(_, _) -> ?NIF.
