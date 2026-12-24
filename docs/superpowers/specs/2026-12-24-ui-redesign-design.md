# Design: UI redesign

**Date:** 2026-12-24
**Status:** Approved and implemented (2026-12-24)

## Intent

The current UI is, in the owner's words, atrocious: two screens, no list of past forecasts, an upload
form that asks users to make technical choices, and results that are charts and tables with no
guidance. The redesign makes it a workspace that leads with what to do.

This is the first of three projects: (1) this redesign, (2) retention targeting, (3) wider expansion
(accounts, data connectors). Projects 2 and 3 get their own design documents.

## Decided with the owner

- Layout: a blend of "workspace with sidebar" and "one guided page".
- Look: dark console (near-black background, amber accent, monospace headings, small corner radius).
- Retention targeting will support both a randomised offer test and uploaded past campaign records.
- New build folders go on D: (C: had 12 GB free on 2026-12-24).

## Approaches

| Layout | Trade-off |
|---|---|
| Workspace with sidebar | Past forecasts always in reach, room to grow. Less guidance. |
| One guided page | Easiest for non-analysts. Weak for digging into data. |
| Customer workbench | Good daily tool. Poor overview. |

**Picked:** the first two blended: sidebar and tabs, with "What to do" as the default tab.

Looks considered: clean light, **dark console (picked)**, warm editorial.

Styling (builder's call, stated to the owner): keep SvelteKit, hand-written CSS with design tokens, no
component library and no web fonts, because the customer zip runs offline.

## Screens

**Shell.** Left sidebar: product name, "New forecast", list of past forecasts (newest first, with
queued/running/failed state), help. Below 800 px the sidebar collapses behind a menu button.

**New forecast** (`/`). Drop zone and sample-data button. A name field, pre-filled from the file name.
Precision, CLV range and data retention move into a closed "Advanced options" section with short
labels; the defaults are unchanged. The retention default stays visible as one line of text outside it.

**A forecast** (`/jobs/{id}`), with tabs:

| Tab | Contents |
|---|---|
| What to do (default) | One plain-English headline, action cards, four figures |
| Overview | The distribution charts and totals |
| Customers | Table with search, sort, quality filter, a "slipping away" filter, export |
| Model health | Calibration check, model parameters, fit and interval notes, refit, retention and delete |

A **Retention** tab is added by project 2. No placeholder for it ships in project 1.

**"What to do" rules**
- Headline: share of customers likely active (mean P(alive)) and, when CLV exists, total CLV.
- "Slipping away" card: customers with a usable CLV who are in the top quarter by CLV **and** have
  P(alive) below 0.5. Shows their count and summed CLV; opens the Customers tab filtered to them.
  Hidden when there is no CLV or the count is zero. These thresholds are a starting choice, and the
  card states them.
- Trust card: from the calibration check: matched / did not match / not enough history to check.
- Figures: customers, mean P(alive), expected purchases, calibration verdict.
- The wording never claims an offer will change a customer's behaviour. That is project 2's job.

**Language.** "P(alive)" reads as "Still active" in headings and tables, with the technical term in a
tooltip. CLV reads as "Value", expanded once.

## Server changes

- `jobs.name TEXT` (schema version 7). Sent with the upload, trimmed and length-limited; falls back to
  "Forecast <date>". A refit copies the source name and appends "(high precision)".
- `GET /jobs`: paged list (id, name, status, created_at, n_customers), newest first.
- `GET /jobs/{id}/summary`: adds `slipping: {count, total_clv}` or null.
- `GET /jobs/{id}/results`: adds `segment=slipping`, using the same definition as the summary.
- The frontend tolerates an older API that omits these, as it already does for other fields.

## Goals

- A first-time user gets from file to a clear next step without choosing a technical setting.
- Every past forecast is reachable without its URL.
- Everything the app does today still works, including export, refit, retention and delete.
- Readable dark theme: body text contrast at least 4.5:1, keyboard focus visible, tabs keyboard
  operable, charts themed to match.

## Non-goals

Retention targeting, accounts, renaming forecasts, comparing forecasts, a light theme, changes to any
model or number.

## Anti-goals

- A reskin that keeps the same two screens.
- Advice the data cannot support.
- Anything that needs the internet at run time.

## Testing

Existing C++, frontend and live smoke tests keep passing. New tests cover the list endpoint, the name,
the slipping definition (summary and filter agree), tabs and the advanced-options defaults. The tour
text is updated to match. Screens are checked in a real browser with screenshots, then the customer
zip is rebuilt and tried.

## Left to the builder

Exact spacing and colour values, component boundaries, whether tabs are sub-routes or query
parameters (they must survive a reload), and tour wording.
