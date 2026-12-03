import type { Config, MetaResponse } from '../api/types';

/** The choices the header offers. Not every combination has a strategy file. */
export const PLAYER_OPTIONS = [7, 5, 3] as const;
export const CHIP_OPTIONS = [400, 200, 100, 50, 25] as const;
export const ANTE_OPTIONS = [0, 1, 2, 4] as const;

/** What the person picks in the header. Straddle is not in any trained file yet. */
export interface Setup {
  players: number;
  chips: number;
  ante: number;
  straddle: boolean;
}

/** Fixed inverse temperature per pot: ln(2^40). */
export const INV_TEMP = 40 * Math.LN2;

/**
 * The strategy file for a setup: any file at these players, chips and ante, the tag
 * ignored, preferring the lowest memory stage and then the lowest metas stage.
 * null when nothing is trained for it.
 */
export function resolveStrategy(meta: MetaResponse | null, setup: Setup): Config | null {
  if (!meta || setup.straddle) return null;
  const matches = meta.available
    .filter(
      (entry) =>
        entry.players === setup.players && entry.chips === setup.chips && entry.ante === setup.ante,
    )
    .sort((a, b) => a.memoryStage - b.memoryStage || a.metasStage - b.metasStage);
  if (matches.length === 0) return null;
  const { spec: _spec, ...config } = matches[0];
  return config;
}

/** The first trained file's settings, else the server's defaults. */
export function initialSetup(meta: MetaResponse): Setup {
  const source = meta.available[0] ?? meta.defaults;
  return { players: source.players, chips: source.chips, ante: source.ante, straddle: false };
}
