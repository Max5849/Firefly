/** The keys that play each option, in option-index order. */
export const OPTION_KEYS = ['f', 'c', 's', 'b', 'a'];

export const OPTION_COLORS = [
  'var(--color-act-fold)',
  'var(--color-act-call)',
  'var(--color-act-small)',
  'var(--color-act-big)',
  'var(--color-act-shove)',
];

/** The same five, resolved - the canvas cannot read custom properties. */
export const OPTION_HEX = ['rgb(0, 150, 200)', 'rgb(0, 200, 50)', 'rgb(200, 50, 200)', 'rgb(200, 0, 50)', 'rgb(150, 0, 200)'];
/** Every eliminated combination, whatever eliminated it. */
export const BLACK_HEX = '#000000';
export const SLATE_HEX = '#111111';
export const VOID_HEX = '#000000';
