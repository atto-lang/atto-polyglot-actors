%% demo — echo actor through the console host.
%% Run from langs/erlang:  make demo   (or the commands in the README).
-module(demo).
-export([main/0]).

main() ->
    NifPath = filename:absname("c_src/atto_nif"),
    ok = atto_nif:load(NifPath),
    Pid = atto_nif:spawn(fun(_Actor, Msg) -> #{echoed => Msg} end),
    case Pid of
        0 ->
            io:format("spawn failed~n"),
            halt(1);
        _ ->
            Reply = atto_nif:send(Pid, <<"hello from erlang">>),
            io:format("erlang actor pid=~p echoed=~p~n", [Pid, Reply]),
            case Reply of
                #{echoed := <<"hello from erlang">>} -> ok;
                _ -> halt(1)
            end
    end.
