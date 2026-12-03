import type { SpotSection } from '../api/types';

/** The share of the acting range taking each option at this node - not cumulative. */
export function rangeShare(spot: SpotSection | undefined, option: number): number | null {
  const share = spot?.rangeMix?.[option];
  return typeof share === 'number' && Number.isFinite(share) ? share : null;
}

/**
 * The option's EV over the part of the range that takes it, in chips relative to
 * folding: sum(reach * freq * ev) / sum(reach * freq) over combos with a record.
 */
export function optionEv(spot: SpotSection | undefined, option: number): number | null {
  if (!spot) return null;
  if (option === 0) return 0;
  let weight = 0;
  let total = 0;
  for (const row of spot.combos) {
    if (!row || !row.found || !row.frequencies || !row.evOptions) continue;
    const ev = row.evOptions[option];
    if (ev === null || ev === undefined) continue;
    const w = row.reach * row.frequencies[option];
    if (!(w > 0)) continue;
    weight += w;
    total += w * ev;
  }
  return weight > 0 ? total / weight : null;
}
