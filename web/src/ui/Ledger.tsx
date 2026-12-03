import type { HistoryEntry } from '../api/types';
import { OPTION_COLORS, OPTION_KEYS } from '../hand/seats';
import { optionEv, rangeShare } from '../hand/stats';
import type { Frame, Hand } from '../hand/useHand';
import { formatChips } from './format';
import { LEFT_WIDTH } from './Header';

/** marker, seat, action, range, ev, stack - one grid for every row so the columns line up. */
const ROW = 'grid grid-cols-[2ch_5ch_16ch_11ch_9ch_1fr] w-full px-[1.5ch]';

function pct(share: number | null): string {
  return share === null ? '' : `${Math.round(share * 100)}%`;
}

function ev(value: number | null): string {
  if (value === null) return '';
  const rounded = Math.abs(value) < 0.05 ? 0 : value;
  return rounded.toFixed(1);
}

function Row({
  marker = '',
  seat = '',
  action,
  colour,
  range = '',
  value = '',
  stack = '',
  future = false,
  onPick,
  title,
}: {
  marker?: string;
  seat?: string;
  action: string;
  colour?: string;
  range?: string;
  value?: string;
  stack?: string;
  future?: boolean;
  onPick?: () => void;
  title?: string;
}) {
  const cells = (
    <>
      <span className="label">{marker}</span>
      <span>{seat}</span>
      <span style={{ color: colour }}>{action}</span>
      <span className="label">{range ? `range ${range}` : ''}</span>
      <span className="label">{value ? `ev ${value}` : ''}</span>
      <span className="text-right">{stack}</span>
    </>
  );
  const className = `${ROW}${future ? ' future' : ''}`;
  if (!onPick) {
    return (
      <div className={className} title={title}>
        {cells}
      </div>
    );
  }
  return (
    <button
      type="button"
      className={`${className} pick`}
      title={title}
      onMouseDown={(event) => event.preventDefault()}
      onClick={onPick}
    >
      {cells}
    </button>
  );
}

function StreetRule({ street, board, future, onPick }: { street: string; board?: string; future: boolean; onPick?: () => void }) {
  return (
    <button
      type="button"
      className={`flex w-full items-center gap-[1ch] px-[1.5ch] pt-1 ${onPick ? 'pick' : ''}${future ? ' future' : ''}`}
      onMouseDown={(event) => event.preventDefault()}
      onClick={onPick}
      title={onPick ? 'change these cards' : undefined}
      disabled={!onPick}
    >
      <span style={{ color: 'var(--color-bright)' }}>{street}</span>
      {board ? <span className="label">{board}</span> : null}
      <span className="h-px flex-1" style={{ background: 'var(--color-rule)' }} />
    </button>
  );
}

/** An option the actor at `frame` can take, as a row: name, size, range share, EV, stack after. */
function optionRow(frame: Frame, option: number) {
  const game = frame.response.game!;
  const view = game.options[option];
  const sized = option >= 1 && (view.adds ?? 0) > 0 && view.betTo !== null;
  return {
    action: `${view.name}${sized ? ` ${formatChips(view.betTo!)}` : ''}`,
    colour: OPTION_COLORS[option],
    range: pct(rangeShare(frame.response.spot, option)),
    value: ev(optionEv(frame.response.spot, option)),
    stack: formatChips(game.actor.stack - (view.adds ?? 0)),
  };
}

/** A history line, tagged with the frame it belongs to: the node it produced. */
type Line = { entry: HistoryEntry; frame: number };

function linesOf(frame: Frame | undefined): Line[] {
  const history = frame?.response.game?.history ?? [];
  const lines: Line[] = [];
  let actions = 0;
  for (const entry of history) {
    if (entry.kind === 'action') actions++;
    lines.push({ entry, frame: entry.kind === 'post' ? 0 : actions });
  }
  return lines;
}

export function Ledger({ hand }: { hand: Hand }) {
  const { frames, cursor, pending, ending, atEnd, seatNames, error, loading } = hand;
  const last = frames.length - 1;

  // While a street is being entered, the line stops at the held action.
  const source = pending ? frames[pending.at] : frames[last];
  const lines = linesOf(source);
  const seat = (index: number | undefined) => seatNames[index ?? 0] ?? '';

  const renderLine = ({ entry, frame }: Line, i: number) => {
    const future = !pending && frame > cursor;
    if (entry.kind === 'street') {
      return (
        <StreetRule
          key={i}
          street={entry.street}
          board={entry.board}
          future={future}
          onPick={pending ? undefined : () => hand.editStreet(frame)}
        />
      );
    }
    if (entry.kind === 'post') {
      return (
        <Row
          key={i}
          seat={seat(entry.seat)}
          action={`${entry.name} ${formatChips(entry.betTo)}`}
          range="100%"
          stack={formatChips(entry.stack)}
          onPick={pending ? undefined : () => hand.jumpTo(0)}
          title="go to the first decision"
        />
      );
    }
    if (entry.kind === 'autoFold') {
      return (
        <Row
          key={i}
          seat={seat(entry.seat)}
          action="fold · auto"
          colour={OPTION_COLORS[0]}
          stack={formatChips(entry.stack)}
          future={future}
          title="a seat that has called twice this street folds to a further bet"
        />
      );
    }
    const before = frames[frame - 1];
    const sized = entry.option >= 1 && entry.adds > 0;
    return (
      <Row
        key={i}
        seat={seat(entry.seat)}
        action={`${entry.name}${sized ? ` ${formatChips(entry.betTo)}` : ''}`}
        colour={OPTION_COLORS[entry.option]}
        range={pct(rangeShare(before?.response.spot, entry.option))}
        value={ev(optionEv(before?.response.spot, entry.option))}
        stack={formatChips(entry.stack)}
        future={future}
        onPick={pending ? undefined : () => hand.jumpTo(frame)}
        title="go to this spot"
      />
    );
  };

  // The decision at the cursor sits under the last line at or before it.
  const split = lines.reduce((found, line, i) => (line.frame <= cursor ? i + 1 : found), 0);
  const here = frames[cursor];
  const game = here?.response.game;

  const acting =
    !pending && !atEnd && here && game ? (
      <div className="py-1">
        <Row seat={game.actor.name} action="" stack={formatChips(game.actor.stack)} />
        {game.options.map((option) => {
          if (!option.legal) return null;
          const row = optionRow(here, option.option);
          return (
            <Row
              key={option.option}
              marker=">"
              {...row}
              action={`${OPTION_KEYS[option.option].toUpperCase()} ${row.action}`}
            />
          );
        })}
      </div>
    ) : null;

  const held = pending ? frames[pending.at] : null;
  const entry = pending ? (
    <>
      {held?.response.game ? <Row seat={held.response.game.actor.name} {...optionRow(held, pending.action)} /> : null}
      <StreetRule street={pending.street} future={false} />
      <div className="px-[1.5ch]">
        <span className="label">&gt; </span>
        {pending.rank ? 'S H D C' : 'A K Q J T 9 .. 2'}
        <span className="label"> ({pending.needed - pending.board.length / 2} to go)</span>
      </div>
    </>
  ) : null;

  const endingRow =
    ending && !pending && frames[last]?.response.game ? (
      <Row
        seat={frames[last].response.game!.actor.name}
        {...optionRow(frames[last], ending.option)}
        future={!atEnd}
        onPick={atEnd ? undefined : hand.jumpToEnd}
        title="go to the end of the hand"
      />
    ) : null;

  return (
    <aside
      className="flex shrink-0 flex-col overflow-y-auto border-r py-1"
      style={{ width: LEFT_WIDTH, borderColor: 'var(--color-rule)' }}
    >
      {lines.slice(0, split).map(renderLine)}
      {acting}
      {entry}
      {pending ? null : lines.slice(split).map((line, i) => renderLine(line, split + i))}
      {endingRow}
      {atEnd ? (
        <div className="px-[1.5ch] pt-1">
          <div style={{ color: 'var(--color-bright)' }}>
            HAND COMPLETE{ending?.endedBy === 'showdown' ? ' · showdown' : ''}
          </div>
          <div>
            <span className="label">&gt; </span>N new hand
          </div>
        </div>
      ) : null}
      {frames.length === 0 && loading ? <div className="label px-[1.5ch]">reading…</div> : null}
      {error ? (
        <div className="px-[1.5ch] pt-1" style={{ color: 'var(--color-act-big)' }}>
          {error}
        </div>
      ) : null}
    </aside>
  );
}
