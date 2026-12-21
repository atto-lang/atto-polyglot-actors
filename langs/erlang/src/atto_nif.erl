-module(atto_nif).

%% Erlang binding for the atto actor ABI (console host).
%%
%%   spawn(Fun)  -> Pid    Fun(Actor, Msg) -> ReplyTerm
%%   send(Pid, Msg) -> ReplyTerm
%%
%% The console host is synchronous; this wrapper blocks the caller on a
%% correlation ref so send/2 reads as request/reply.

-export([spawn/1, send/2, load/1]).

-compile({no_auto_import, [spawn/1]}).

%% Load the NIF from an absolute or relative .so path (no priv_dir: the
%% scaffold has no release layout).
load(Path) ->
    erlang:load_nif(Path, 0).

-spec spawn(fun((non_neg_integer(), term()) -> term())) -> pid() | 0.
spawn(Fun) when is_function(Fun, 2) ->
    Parent = self(),
    Helper =
        erlang:spawn(fun Loop() ->
            receive
                {nif_call, Ref, Actor, Msg} ->
                    Parent ! {nif_reply, Ref, Fun(Actor, Msg)},
                    Loop()
            end
        end),
    nif_spawn(Fun, Helper).

-spec send(pid() | non_neg_integer(), term()) -> term().
send(Pid, Msg) ->
    Ref = erlang:make_ref(),
    _ = nif_send(Pid, Ref, Msg),
    receive
        {nif_reply, Ref, V} -> V
    end.

%% Replaced by the NIF on load/1.
nif_spawn(_Fun, _Helper) -> erlang:nif_error(nif_not_loaded).
nif_send(_Pid, _Ref, _Msg) -> erlang:nif_error(nif_not_loaded).
