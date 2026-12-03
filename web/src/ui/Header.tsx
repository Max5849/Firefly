import { SUIT_PIPS, WIRE_SUITS } from '../grid/comboIndex';
import type { Hand } from '../hand/useHand';
import { ANTE_OPTIONS, CHIP_OPTIONS, PLAYER_OPTIONS } from '../hand/model';
import type { Setup } from '../hand/model';
import { formatChips } from './format';

export const LEFT_WIDTH = '52ch';

const SUIT_COLOUR: Record<string, string> = {
  c: '#34d058',
  d: '#4c9aff',
  h: '#ff4d4d',
  s: '#ffffff',
};

/** One board box: a card, a rank still waiting for its suit, or empty. */
function BoardBox({ text }: { text: string }) {
  const rank = text[0] ?? '';
  const suit = text[1] ?? '';
  return (
    <span className="opt inline-block w-[4ch] text-center" style={{ color: 'var(--color-chalk)' }}>
      {rank ? (
        <>
          {rank}
          {suit ? (
            <span style={{ color: SUIT_COLOUR[suit] }}>{SUIT_PIPS[WIRE_SUITS.indexOf(suit)]}</span>
          ) : (
            <span style={{ color: 'var(--color-ash)' }}>_</span>
          )}
        </>
      ) : (
        ' '
      )}
    </span>
  );
}

function Choice<T>({
  label,
  values,
  value,
  show,
  onPick,
}: {
  label: string;
  values: readonly T[];
  value: T;
  show?: (value: T) => string;
  onPick: (value: T) => void;
}) {
  return (
    <span className="flex items-center gap-[1ch]">
      <span className="label">{label}</span>
      {values.map((entry) => (
        <button
          key={String(entry)}
          type="button"
          className={`opt pick${entry === value ? ' on' : ''}`}
          onMouseDown={(event) => event.preventDefault()}
          onClick={() => entry !== value && onPick(entry)}
        >
          {show ? show(entry) : String(entry)}
        </button>
      ))}
    </span>
  );
}

export function Header({ hand }: { hand: Hand }) {
  const { setup, setSetup, pending, current, atEnd } = hand;
  const game = current?.response.game;

  let board = game?.board ?? '';
  if (pending) board = pending.board + (pending.rank ?? '');
  const cards = Array.from({ length: 5 }, (_, i) => board.slice(i * 2, i * 2 + 2));
  const pot = game ? (atEnd ? game.pot : game.actor.potAfterCall) : null;

  const pick = (patch: Partial<Setup>) => setup && setSetup({ ...setup, ...patch });

  return (
    <header className="shrink-0 border-b" style={{ borderColor: 'var(--color-rule)' }}>
      <div className="px-[1.5ch] pt-1" style={{ color: 'var(--color-bright)' }}>
        TashtegoGTO
      </div>
      <div className="flex items-center">
        <div className="flex shrink-0 items-center gap-[1ch] px-[1.5ch] py-1" style={{ width: LEFT_WIDTH }}>
          <span className="label">pot</span>
          <span className="inline-block w-[6ch]">{pot === null ? '-' : formatChips(pot)}</span>
          {cards.map((text, i) => (
            <BoardBox key={i} text={text} />
          ))}
        </div>
        {setup ? (
          <div className="flex flex-1 items-center justify-evenly py-1">
            <Choice label="players" values={PLAYER_OPTIONS} value={setup.players} onPick={(players) => pick({ players })} />
            <Choice label="chips" values={CHIP_OPTIONS} value={setup.chips} onPick={(chips) => pick({ chips })} />
            <Choice label="ante" values={ANTE_OPTIONS} value={setup.ante} onPick={(ante) => pick({ ante })} />
            <Choice
              label="straddle"
              values={[false, true] as const}
              value={setup.straddle}
              show={(on) => (on ? 'on' : 'off')}
              onPick={(straddle) => pick({ straddle })}
            />
          </div>
        ) : null}
      </div>
    </header>
  );
}
