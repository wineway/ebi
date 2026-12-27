"""Shared explicit Monad definitions for generic dispatch and effect tests."""

MONAD = """-module(monad).
-kind M :: type() -> type().
-callback pure(A) -> M(A).
-callback bind(M(A), fun((A) -> ebi:app(M, B))) -> M(B).
"""
RESULT = """-module(result).
-behaviour(monad, [result/1]).
-export([pure/1, bind/2]).
-export_type([result/1]).
-type result(T) :: {error, atom()} | {ok, T}.
-spec pure(T) -> result(T).
pure(X) -> {ok, X}.
-spec bind(result(T), fun((T) -> result(U))) -> result(U).
bind({error, Reason}, _) -> {error, Reason};
bind({ok, X}, F) -> F(X).
"""
