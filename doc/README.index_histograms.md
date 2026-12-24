# Index histograms

Author: Tomasz Dubiel

Co-authored: Claude

## Purpose

The optimizer knows how many distinct keys every index has, but it does not know how these keys are distributed.
Therefore `STATUS = 1` and `STATUS = 0` had the same estimated selectivity even if the first value is stored in 0.1% of rows and the second one in 99% of rows.
Ranges (`<`, `>`, `BETWEEN`, `STARTING WITH`) were estimated by the hardcoded factors regardless of the compared values.

A histogram describes the distribution of values of the **leading segment** of an index.
The optimizer uses it to estimate the number of rows and, consequently, to choose the join order, the join method and the indices.

## When it is used

A histogram is used if the compared value is known when the statement is prepared, i.e. it is a literal or a cast of a literal:

- `=`, `<>`, `IS NOT DISTINCT FROM`, `IN (<list>)`, `IS NULL`
- `<`, `<=`, `>`, `>=`, `BETWEEN`, `STARTING WITH`
- the same conditions that are evaluated as a filter, if the field is the leading segment of any (not conditional, not expression) index

A range of the second or the following segment of a compound index, e.g. `TYPE = 1 AND DOC_DATE >= DATE '2026-01-01'` and the index `(TYPE, DOC_DATE)`, is estimated by the histogram of another index starting with this field, if it exists.

Values of parameters, PSQL variables and fields of other tables are not known when the statement is prepared.
These conditions are estimated in the same way as before. The only exception is `IS NULL`, it has no value and always uses the histogram.

## Collecting

There is no special command. A histogram is collected together with the index selectivity:

- when an index is created or activated, thus also by the database restore
- by `SET STATISTICS INDEX <name>`

Like the selectivity, it is not updated automatically when data is changed.
Empty indices (less than 2 entries) do not have a histogram.

## Configuration

`UseIndexHistograms` in `firebird.conf` or `databases.conf`, boolean, `true` by default, per-database.
It affects only the optimizer. Histograms are collected regardless of this setting.

## Implementation notes

- A histogram is a list of up to 200 steps. Every step has an upper bound, number of entries equal to the bound, number of entries and distinct keys between the prior bound and this one. Frequent values always become the bounds, so they are counted exactly.
- The bounds are binary index keys truncated to 60 bytes. There is no dependency on data types and collations.
- A histogram takes one page of the new type 11 (`pag_histogram`), located in the page space of its index. The page is referenced by `irtd_histogram` in the descriptor of the leading segment on the index root page. It contains parts of keys, so it is encrypted if the database is encrypted.
- The reference is stored per segment, so histograms of the other segments can be added later without changing the ODS. The price is a lower limit of indices per table: 409 instead of 454 single-segment indices for the 16 KB page.
- `irtd` is extended, so the ODS version is 14.1. Databases with ODS 14.0 (snapshots of the unreleased Firebird 6) can not be opened and must be restored from a backup made by the prior engine.

## Known limitations

- Only the leading segment is described. Selectivity of the equality for the following segments is scaled proportionally.
- Equality for a case insensitive collation is estimated as `STARTING WITH`, because the index is scanned this way.
- There is no correlation between different columns and tables.
- Statistics that was not recomputed for a long time describes the old data.
