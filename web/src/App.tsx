import { useEffect, useState } from 'react';
import { RangeGrid } from './grid/RangeGrid';
import { useHand } from './hand/useHand';
import { Header } from './ui/Header';
import { Ledger } from './ui/Ledger';

export default function App() {
  const hand = useHand();
  const [locked, setLocked] = useState<number | null>(null);
  const { handleKey } = hand;

  // The hand is played from the keyboard, so the listener is on the window.
  useEffect(() => {
    function onKeyDown(event: KeyboardEvent) {
      if (event.metaKey || event.ctrlKey || event.altKey) return;
      const target = event.target as HTMLElement | null;
      if (target?.tagName === 'INPUT' || target?.tagName === 'TEXTAREA' || target?.tagName === 'SELECT') return;
      if (target?.tagName === 'BUTTON' && (event.key === ' ' || event.key === 'Enter')) {
        target.blur();
        event.preventDefault();
        return;
      }
      if (event.key === 'Escape') {
        setLocked(null);
        return;
      }
      if (event.key === 'Backspace') event.preventDefault();
      handleKey(event.key);
    }
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [handleKey]);

  // The grid empties at the end of the hand rather than freezing on a stale range.
  const response = hand.atEnd || hand.untrained ? null : (hand.current?.response ?? null);

  return (
    <div className="flex h-full flex-col">
      <Header hand={hand} />
      <div className="flex min-h-0 flex-1">
        <Ledger hand={hand} />
        <RangeGrid response={response} untrained={hand.untrained} locked={locked} onLock={setLocked} />
        {/* Right column: left blank until it is designed. */}
        <aside className="w-[34ch] shrink-0 border-l" style={{ borderColor: 'var(--color-rule)' }} />
      </div>
    </div>
  );
}
