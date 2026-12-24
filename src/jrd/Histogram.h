/*
 *  The contents of this file are subject to the Initial
 *  Developer's Public License Version 1.0 (the "License");
 *  you may not use this file except in compliance with the
 *  License. You may obtain a copy of the License at
 *  http://www.ibphoenix.com/main.nfs?a=ibphoenix&page=ibp_idpl.
 *
 *  Software distributed under the License is distributed AS IS,
 *  WITHOUT WARRANTY OF ANY KIND, either express or implied.
 *  See the License for the specific language governing rights
 *  and limitations under the License.
 *
 *  Value distribution histograms for index keys, see issue #2111
 *  and doc/README.index_histograms.md
 *
 *  Author: Tomasz Dubiel
 *  Co-authored: Claude
 */

#ifndef JRD_HISTOGRAM_H
#define JRD_HISTOGRAM_H

#include "../common/classes/array.h"
#include "../common/classes/objects_array.h"
#include "../jrd/btr.h"
#include "../jrd/ods.h"

namespace Jrd
{

// What:
//   A histogram describes the distribution of values of the leading index segment.
//   It is a list of steps ordered as the index itself. Every step has:
//    - an upper bound, which is a key existing in the index (maybe truncated),
//    - number of index entries equal to the bound,
//    - number of index entries and distinct keys between the prior bound and this one.
//
// Why:
//   Index selectivity (1 / number of distinct keys) is the same for every value, and ranges are
//   estimated by the hardcoded factors. Both are wrong by orders of magnitude if data is skewed.
//
// Design notes:
//   - Frequent values become the bounds, so the same list serves both as the list of
//     "most common values" (equality) and as an equi-depth histogram (ranges).
//   - Bounds are binary index keys. They are ordered by memcmp(), so nothing here depends
//     on data types and collations, and no conversion of the stored values is ever needed.
//   - Data is collected while leaf pages are read or created anyway (SET STATISTICS, index creation),
//     so there are no additional page reads.


// Leading segment of an index key, in the same binary form as it is stored in the index.

struct HistogramKey
{
	// Longer keys are truncated: long strings must not leave a place for a few steps only.
	// It must be a multiple of (STUFF_COUNT + 1), otherwise the last group of a truncated
	// compound key would be incomplete. It also must be less than 128, see Histogram.cpp.
	static constexpr unsigned MAX_LENGTH = 60;

	UCHAR data[MAX_LENGTH];
	UCHAR length = 0;
	bool truncated = false;

	void assign(const UCHAR* key, unsigned keyLength);

	// Extract the leading segment of the whole key, return false if it is NULL
	bool extract(const UCHAR* key, unsigned keyLength, unsigned segments, bool descending);

	// Turn the prefix into the lowest (highest) key starting with it, in the index order
	void expand(bool highest);

	// Length of the leading segment inside of the whole key
	static unsigned getLeadingLength(const UCHAR* key, unsigned keyLength, unsigned segments, bool descending);
};

struct HistogramStep
{
	HistogramKey bound;
	double rangeRows = 0;		// entries between the prior bound and this one, exclusively
	double rangeKeys = 0;		// distinct keys between the prior bound and this one
	double boundRows = 0;		// entries equal to the bound
	double boundKeys = 1;		// distinct keys represented by the bound (may be > 1 if truncated)
	double priorRows = 0;		// entries in all prior steps, not stored but calculated by load()
};

// Collects a histogram from the ordered stream of index keys.
//
// Number of keys is not known in advance and keys can not be read twice. Thus every key starts
// as a separate step, and when there are too many of them the wanted depth (number of entries
// per step) is doubled and the adjacent steps are merged until they reach this depth.
// Values that are more frequent than the depth are never merged, so they are counted exactly.
// Memory usage is limited by MAX_STEPS * 2 steps regardless of the index size.

class HistogramBuilder
{
public:
	// Accuracy of a range is about 1 / MAX_STEPS. More steps make every prepare more expensive.
	static constexpr unsigned MAX_STEPS = 200;

	// Smaller indices have no histogram: a page per index would be a noticeable waste for databases
	// with thousands of empty tables. But small not empty tables do need it: usually they are joined with
	// the big ones, so a mistake (1 row instead of 6) is multiplied by the cost of the whole inner loop.
	static constexpr FB_UINT64 MIN_ROWS = 2;

	HistogramBuilder(MemoryPool& pool, unsigned segments, bool descending)
		: m_steps(pool), m_segments(segments), m_descending(descending)
	{}

	// "Same" is a hint of the caller that the leading segment is the same as in the prior call.
	// It allows to skip processing of duplicates, as this code is called for every index entry.
	// But the hint is wrong when the descending compound index has a string after the longer one
	// it is a prefix of ('AB12' after 'AB123') and the shorter one takes whole groups. So check the length.
	void add(const UCHAR* key, unsigned keyLength, bool same)
	{
		if (same && m_total && isSameLength(key, keyLength))
		{
			++m_total;

			if (m_currentNull)
				++m_nulls;
			else
				++m_currentRows;
		}
		else
			addNew(key, keyLength);
	}

	// Reduce the number of steps to fit the page
	void finish(unsigned pageSize);

	bool isEmpty() const
	{
		return m_total < MIN_ROWS;
	}

	// Store collected data on the page (after the page header is set up)
	void store(Ods::index_histogram_page* page, unsigned pageSize) const;

private:
	bool isSameLength(const UCHAR* key, unsigned keyLength) const
	{
		return m_segments == 1 ||
			HistogramKey::getLeadingLength(key, keyLength, m_segments, m_descending) == m_currentLength;
	}

	void addNew(const UCHAR* key, unsigned keyLength);
	void flush();
	void compact(double depth);
	unsigned getStoredLength() const;

	Firebird::Array<HistogramStep> m_steps;
	HistogramKey m_current;
	const unsigned m_segments;
	const bool m_descending;
	unsigned m_currentLength = 0;		// not truncated length of the current leading segment
	bool m_currentNull = false;
	double m_currentRows = 0;
	double m_currentKeys = 0;
	double m_depth = 1;					// wanted number of entries per step
	FB_UINT64 m_total = 0;
	FB_UINT64 m_nulls = 0;
};

// In-memory copy of the histogram used by the optimizer.
//
// All results are fractions of the total number of index entries (NULLs included), i.e. they have
// the same meaning as the index selectivity. Results are never zero: statistics is a snapshot
// of the past, and zero cardinality would make all alternative plans equally cheap.

class Histogram
{
public:
	explicit Histogram(MemoryPool& pool)
		: m_steps(pool)
	{}

	bool load(const Ods::index_histogram_page* page, unsigned pageSize, USHORT itype, unsigned segments, bool descending);

	double getNullFraction() const
	{
		return m_nullFraction;
	}

	// Minimal reasonable estimation: one row
	double getMinFraction() const
	{
		return 1 / m_total;
	}

	double getEqualFraction(const HistogramKey& key) const;

	// Fraction of entries whose key starts with the given bytes
	double getPrefixFraction(const HistogramKey& key) const;

	// Fraction of entries between the bounds in the index order (i.e. the "lower" bound is
	// the greatest value if index is descending). Bound may be missing.
	double getRangeFraction(const HistogramKey* lower, bool excludeLower,
		const HistogramKey* upper, bool excludeUpper) const;

private:
	int compare(const HistogramKey& key1, const HistogramKey& key2) const;
	// Assumed number of entries out of the known range: a half of the average step
	double getUnknownRows() const
	{
		return m_rows / HistogramBuilder::MAX_STEPS / 2;
	}

	const HistogramStep* find(const HistogramKey& key) const;
	bool isOutside(const HistogramKey& key) const;
	const HistogramKey* getPriorBound(const HistogramStep* step) const;
	double interpolate(const HistogramKey* prior, const HistogramKey& bound, const HistogramKey& key) const;
	double countBefore(const HistogramKey& key, bool inclusive) const;
	bool getNumber(const HistogramKey& key, double& value) const;

	Firebird::Array<HistogramStep> m_steps;
	double m_total = 0;
	double m_rows = 0;		// not NULL entries
	double m_keys = 0;		// distinct keys
	double m_nullFraction = 0;
	unsigned m_segments = 1;
	USHORT m_itype = 0;
	bool m_descending = false;
};

// Histograms loaded while the statement is being compiled.
//
// The optimizer estimates the same condition many times while it tries different join orders,
// and the same table could be used by many streams. So every page is read once per statement,
// and all estimations inside one statement are consistent even if statistics is updated meanwhile.

class HistogramCache
{
public:
	explicit HistogramCache(MemoryPool& pool)
		: m_items(pool)
	{}

	const Histogram* get(thread_db* tdbb, jrd_rel* relation, const index_desc* idx);

private:
	struct Item
	{
		explicit Item(MemoryPool& pool)
			: histogram(pool)
		{}

		MetaId relationId = 0;
		MetaId indexId = 0;
		bool usable = false;
		Histogram histogram;
	};

	Firebird::ObjectsArray<Item> m_items;
};

} // namespace Jrd

#endif // JRD_HISTOGRAM_H
