import { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { ApiError, getMeta, postStrategy } from '../api/client';
import type { ApiFailure } from '../api/client';
import type { Config, MetaResponse, StrategyResponse } from '../api/types';
import { cardCount, optionFromKey, rankFromKey, suitFromKey } from './keys';
import { INV_TEMP, initialSetup, resolveStrategy } from './model';
import type { Setup } from './model';

/** One settled node: frames[k] is the node after k actions. */
export interface Frame {
  actions: number[];
  board: string;
  response: StrategyResponse;
}

/**
 * Board entry for the street that `action`, played at frames[at], opens. `replace` is
 * set when an existing street is being re-dealt: the frames after it are replayed on
 * the new cards once the street is complete.
 */
export interface Pending {
  at: number;
  action: number;
  base: string;
  board: string;
  rank: string | null;
  /** Total board cards the street needs. */
  needed: number;
  street: string;
  replace: boolean;
}

/** The action after the last frame that ended the hand. */
export interface Ending {
  option: number;
  endedBy: string;
}

type SendResult = { ok: true; frame: Frame } | { ok: false; failure: ApiFailure };

export function useHand() {
  const [meta, setMeta] = useState<MetaResponse | null>(null);
  const [setup, setSetupState] = useState<Setup | null>(null);
  const [frames, setFrames] = useState<Frame[]>([]);
  const [cursor, setCursor] = useState(0);
  const [ending, setEnding] = useState<Ending | null>(null);
  /** True while the view is on the ending rather than on frames[cursor]. */
  const [atEnd, setAtEnd] = useState(false);
  const [pending, setPending] = useState<Pending | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [untrained, setUntrained] = useState(false);
  const [loading, setLoading] = useState(false);

  const strategy = useMemo(() => (setup ? resolveStrategy(meta, setup) : null), [meta, setup]);

  // A newer keystroke must win, so every request supersedes the one before it.
  const inflight = useRef<AbortController | null>(null);
  // Keys are ignored while a board change replays the frames after it.
  const replaying = useRef(false);

  const send = useCallback(
    async (config: Config, actions: number[], board: string): Promise<SendResult> => {
      inflight.current?.abort();
      const controller = new AbortController();
      inflight.current = controller;
      setLoading(true);
      try {
        const response = await postStrategy(
          { config, invTemp: INV_TEMP, actions, board },
          controller.signal,
        );
        return { ok: true, frame: { actions, board, response } };
      } catch (caught) {
        if (caught instanceof ApiError) return { ok: false, failure: caught.failure };
        if (caught instanceof DOMException && caught.name === 'AbortError') {
          return { ok: false, failure: { kind: 'other', message: 'superseded' } };
        }
        return {
          ok: false,
          failure: { kind: 'other', message: caught instanceof Error ? caught.message : 'failed' },
        };
      } finally {
        if (inflight.current === controller) {
          inflight.current = null;
          setLoading(false);
        }
      }
    },
    [],
  );

  /** Back to the opening preflop node. */
  const reset = useCallback(
    async (config: Config | null) => {
      inflight.current?.abort();
      replaying.current = false;
      setFrames([]);
      setCursor(0);
      setEnding(null);
      setAtEnd(false);
      setPending(null);
      setError(null);
      setUntrained(config === null);
      if (!config) return;
      const result = await send(config, [], '');
      if (result.ok) {
        setFrames([result.frame]);
      } else if (result.failure.kind === 'strategyMissing') {
        setUntrained(true);
      } else if (result.failure.message !== 'superseded') {
        setError(result.failure.message);
      }
    },
    [send],
  );

  useEffect(() => {
    let cancelled = false;
    getMeta()
      .then((loaded) => {
        if (cancelled) return;
        if (!loaded.defaults || loaded.defaults.metasStage === undefined) {
          setError(
            'the API is an older server build than this page - rebuild and restart build/server',
          );
          return;
        }
        setMeta(loaded);
        setSetupState(initialSetup(loaded));
      })
      .catch((caught: unknown) => {
        if (!cancelled) setError(caught instanceof Error ? caught.message : 'could not reach the server');
      });
    return () => {
      cancelled = true;
    };
  }, []);

  // Every change of setup - including the first - starts a new hand on its file.
  useEffect(() => {
    if (setup) void reset(strategy);
  }, [setup, strategy, reset]);

  const setSetup = useCallback((next: Setup) => setSetupState(next), []);

  /** Play an option at the cursor. Repeating the stored next action only moves forward. */
  const play = useCallback(
    async (option: number) => {
      if (!strategy) return;
      const here = frames[cursor];
      if (!here) return;
      const last = frames.length - 1;
      if (cursor < last && frames[cursor + 1].actions[cursor] === option) {
        setCursor(cursor + 1);
        return;
      }
      if (cursor === last && ending?.option === option) {
        setAtEnd(true);
        return;
      }

      const result = await send(strategy, [...here.actions, option], here.board);
      if (result.ok) {
        setFrames([...frames.slice(0, cursor + 1), result.frame]);
        setCursor(cursor + 1);
        setEnding(null);
        setError(null);
        return;
      }
      const { failure } = result;
      switch (failure.kind) {
        case 'needsBoard':
          setPending({
            at: cursor,
            action: option,
            base: here.board,
            board: here.board,
            rank: null,
            needed: failure.needed,
            street: failure.street,
            replace: false,
          });
          setError(null);
          break;
        case 'handEnded':
          setFrames(frames.slice(0, cursor + 1));
          setEnding({ option, endedBy: failure.endedBy });
          setAtEnd(true);
          setError(null);
          break;
        case 'illegal':
          setError(failure.reason);
          break;
        case 'strategyMissing':
          setUntrained(true);
          break;
        case 'other':
          if (failure.message !== 'superseded') setError(failure.message);
          break;
      }
    },
    [strategy, frames, cursor, ending, send],
  );

  /** The street's cards are in: send the held action, then replay what followed if re-dealing. */
  const commitBoard = useCallback(
    async (held: Pending) => {
      if (!strategy) return;
      const from = frames[held.at];
      if (!from) return;
      const result = await send(strategy, [...from.actions, held.action], held.board);
      if (!result.ok) {
        if (result.failure.kind === 'handEnded') {
          setPending(null);
          setFrames(frames.slice(0, held.at + 1));
          setEnding({ option: held.action, endedBy: result.failure.endedBy });
          setAtEnd(true);
        } else if (result.failure.message !== 'superseded') {
          // A duplicate card lands here: drop it so the board can be retyped.
          setPending({ ...held, board: held.board.slice(0, -2), rank: null });
          setError(result.failure.message);
        }
        return;
      }

      const kept = [...frames.slice(0, held.at + 1), result.frame];
      setPending(null);
      setError(null);

      if (!held.replace) {
        setFrames(kept);
        setCursor(held.at + 1);
        setEnding(null);
        return;
      }

      // Re-dealt street: every later node is asked for again on the new cards, keeping
      // the cards of any later street. A later card that now collides stops the replay
      // and opens entry for that street.
      replaying.current = true;
      const old = frames;
      const prefix = held.board;
      for (let j = held.at + 2; j < old.length; j++) {
        const board = prefix + old[j].board.slice(prefix.length);
        const next = await send(strategy, old[j].actions, board);
        if (!replaying.current) return;
        if (next.ok) {
          kept.push(next.frame);
          continue;
        }
        if (next.failure.message === 'superseded') {
          replaying.current = false;
          return;
        }
        replaying.current = false;
        const before = kept[j - 1];
        setFrames(kept);
        setCursor(j - 1);
        setEnding(null);
        setPending({
          at: j - 1,
          action: old[j].actions[j - 1],
          base: before.board,
          board: before.board,
          rank: null,
          needed: cardCount(old[j].board),
          street: old[j].response.game?.street ?? 'board',
          replace: true,
        });
        setError(next.failure.message);
        return;
      }
      replaying.current = false;
      setFrames(kept);
      setCursor(held.at + 1);
    },
    [strategy, frames, send],
  );

  /** Move the view to a frame without discarding anything after it. */
  const jumpTo = useCallback(
    (frame: number) => {
      if (replaying.current) return;
      inflight.current?.abort();
      setPending(null);
      setError(null);
      setAtEnd(false);
      setCursor(Math.max(0, Math.min(frames.length - 1, frame)));
    },
    [frames.length],
  );

  const jumpToEnd = useCallback(() => {
    if (replaying.current || !ending) return;
    setPending(null);
    setError(null);
    setCursor(frames.length - 1);
    setAtEnd(true);
  }, [ending, frames.length]);

  /** Re-deal the street that frames[frame] opened. */
  const editStreet = useCallback(
    (frame: number) => {
      if (replaying.current || frame < 1 || frame >= frames.length) return;
      inflight.current?.abort();
      const before = frames[frame - 1];
      const opened = frames[frame];
      setError(null);
      setAtEnd(false);
      setCursor(frame - 1);
      setPending({
        at: frame - 1,
        action: opened.actions[frame - 1],
        base: before.board,
        board: before.board,
        rank: null,
        needed: cardCount(opened.board),
        street: opened.response.game?.street ?? 'board',
        replace: true,
      });
    },
    [frames],
  );

  const back = useCallback(() => {
    setError(null);
    if (pending) {
      if (pending.rank) setPending({ ...pending, rank: null });
      else if (cardCount(pending.board) > cardCount(pending.base))
        setPending({ ...pending, board: pending.board.slice(0, -2) });
      else setPending(null);
      return;
    }
    if (atEnd) {
      setAtEnd(false);
      return;
    }
    if (cursor > 0) setCursor(cursor - 1);
  }, [pending, atEnd, cursor]);

  const handleKey = useCallback(
    (raw: string) => {
      if (replaying.current) return;
      const key = raw.length === 1 ? raw.toLowerCase() : raw;

      if (key === 'Backspace') {
        back();
        return;
      }
      if (key === 'n' && !pending) {
        void reset(strategy);
        return;
      }
      if (pending) {
        if (!pending.rank) {
          const rank = rankFromKey(key);
          if (rank) setPending({ ...pending, rank });
          return;
        }
        const suit = suitFromKey(key);
        if (!suit) return;
        const next = { ...pending, board: pending.board + pending.rank + suit, rank: null };
        setPending(next);
        if (cardCount(next.board) === next.needed) void commitBoard(next);
        return;
      }
      if (atEnd) return;
      const option = optionFromKey(key);
      if (option >= 0 && frames[cursor]?.response.game?.legal[option]) void play(option);
    },
    [back, pending, reset, strategy, commitBoard, atEnd, frames, cursor, play],
  );

  return {
    meta,
    setup,
    setSetup,
    strategy,
    frames,
    cursor,
    current: frames[cursor] ?? null,
    ending,
    atEnd,
    pending,
    error,
    untrained,
    loading,
    seatNames: meta?.seats[String(strategy?.players ?? setup?.players ?? 0)] ?? [],
    handleKey,
    jumpTo,
    jumpToEnd,
    editStreet,
  };
}

export type Hand = ReturnType<typeof useHand>;
