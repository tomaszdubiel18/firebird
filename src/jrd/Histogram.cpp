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

#include "firebird.h"
#include "../jrd/jrd.h"
#include "../jrd/Histogram.h"
#include "../jrd/btr_proto.h"

#include <cmath>

using namespace Firebird;
using namespace Jrd;

namespace
{
	// Compound keys are stored as groups: segment marker and STUFF_COUNT bytes of data
	constexpr unsigned GROUP_LENGTH = Ods::STUFF_COUNT + 1;

	// Highest bit of the stored bound length
	constexpr UCHAR TRUNCATED_FLAG = 0x80;

	static_assert(HistogramKey::MAX_LENGTH % GROUP_LENGTH == 0, "Truncated group in the compound key");
	static_assert(HistogramKey::MAX_LENGTH < TRUNCATED_FLAG, "Length of the bound does not fit");

	// Compare keys in the same order as they are stored in the index
	int compareKeys(const HistogramKey& key1, const HistogramKey& key2, bool descending)
	{
		const int result = memcmp(key1.data, key2.data, MIN(key1.length, key2.length));

		if (result)
			return result;

		if (key1.length == key2.length)
			return 0;

		// Shorter key goes first in ascending index and last in descending one
		return ((key1.length < key2.length) != descending) ? -1 : 1;
	}

	// Value of up to eight bytes following the common prefix
	double getBytesValue(const UCHAR* data, unsigned length, unsigned offset, UCHAR pad)
	{
		double value = 0;

		for (unsigned i = 0; i < sizeof(FB_UINT64); i++)
			value = value * 256 + (offset + i < length ? data[offset + i] : pad);

		return value;
	}

	// Steps have variable length, so their numbers are not aligned on the page
	template <typename T>
	void put(UCHAR*& ptr, T value)
	{
		memcpy(ptr, &value, sizeof(T));
		ptr += sizeof(T);
	}

	template <typename T>
	T get(const UCHAR*& ptr)
	{
		T value;
		memcpy(&value, ptr, sizeof(T));
		ptr += sizeof(T);
		return value;
	}
}


// HistogramKey

void HistogramKey::assign(const UCHAR* key, unsigned keyLength)
{
	truncated = (keyLength > MAX_LENGTH);
	length = (UCHAR) MIN(keyLength, MAX_LENGTH);
	memcpy(data, key, length);
}

unsigned HistogramKey::getLeadingLength(const UCHAR* key, unsigned keyLength, unsigned segments, bool descending)
{
	if (segments == 1)
		return keyLength;

	// Every group of the compound key starts with the segment marker: (number of segments - position).
	// The whole key is complemented if index is descending.
	const UCHAR marker = UCHAR(descending ? ~segments : segments);
	unsigned end = 0;

	while (end < keyLength && key[end] == marker)
		end += GROUP_LENGTH;

	return MIN(end, keyLength);
}

void HistogramKey::expand(bool highest)
{
	while (length < MAX_LENGTH)
		data[length++] = highest ? 0xFF : 0;
}

bool HistogramKey::extract(const UCHAR* key, unsigned keyLength, unsigned segments, bool descending)
{
	if (segments == 1)
	{
		// NULL is an empty key in ascending index and a single 0xFF byte in descending one
		if (!keyLength || (descending && keyLength == 1 && key[0] == 0xFF))
			return false;

		assign(key, keyLength);
		return true;
	}

	const unsigned end = getLeadingLength(key, keyLength, segments, descending);

	// The same rules, but descending NULL is padded up to the group length.
	// It can not be mixed up with a value: compress() never makes such first byte for values.
	if (!end || (descending && end <= GROUP_LENGTH && end > 1 && key[1] == 0xFF))
		return false;

	assign(key, end);
	return true;
}


// HistogramBuilder

void HistogramBuilder::addNew(const UCHAR* key, unsigned keyLength)
{
	HistogramKey newKey;
	const bool isNull = !newKey.extract(key, keyLength, m_segments, m_descending);

	++m_total;
	m_currentLength = HistogramKey::getLeadingLength(key, keyLength, m_segments, m_descending);

	if (isNull)
	{
		flush();
		m_currentNull = true;
		++m_nulls;
		return;
	}

	if (!m_currentNull && m_currentRows &&
		newKey.length == m_current.length && newKey.truncated == m_current.truncated &&
		memcmp(newKey.data, m_current.data, newKey.length) == 0)
	{
		// Keys are different but the difference is truncated. Keep them as the single bound,
		// number of keys allows to calculate the average number of entries per key.
		++m_currentRows;

		if (newKey.truncated)
			++m_currentKeys;

		return;
	}

	flush();
	m_currentNull = false;
	m_current = newKey;
	m_currentRows = 1;
	m_currentKeys = 1;
}

void HistogramBuilder::flush()
{
	if (!m_currentRows)
		return;

	HistogramStep* last = m_steps.hasData() ? &m_steps.back() : nullptr;

	if (last && m_steps.getCount() > 1 &&
		last->rangeRows + last->boundRows + m_currentRows <= m_depth)
	{
		// Extend the last step: its bound becomes an ordinary key inside of the step
		last->rangeRows += last->boundRows;
		last->rangeKeys += last->boundKeys;
	}
	else
	{
		last = &m_steps.add();
		*last = HistogramStep();
	}

	last->bound = m_current;
	last->boundRows = m_currentRows;
	last->boundKeys = m_currentKeys;
	m_currentRows = 0;

	while (m_steps.getCount() >= MAX_STEPS * 2)
	{
		m_depth *= 2;
		compact(m_depth);
	}
}

void HistogramBuilder::compact(double depth)
{
	// The first step is never merged. Thus the lowest key is always known
	// and there is no range without the lower bound, it is required to interpolate.

	FB_SIZE_T target = 0;

	for (FB_SIZE_T i = 1; i < m_steps.getCount(); i++)
	{
		HistogramStep& prior = m_steps[target];
		const HistogramStep& step = m_steps[i];

		if (target && prior.rangeRows + prior.boundRows + step.rangeRows + step.boundRows <= depth)
		{
			const double rows = prior.rangeRows + prior.boundRows;
			const double keys = prior.rangeKeys + prior.boundKeys;

			prior = step;
			prior.rangeRows += rows;
			prior.rangeKeys += keys;
		}
		else if (++target != i)
			m_steps[target] = step;
	}

	m_steps.shrink(target + 1);
}

unsigned HistogramBuilder::getStoredLength() const
{
	unsigned length = offsetof(Ods::index_histogram_page, hst_data);

	for (const auto& step : m_steps)
		length += sizeof(float) * 4 + 1 + step.bound.length;

	return length;
}

void HistogramBuilder::finish(unsigned pageSize)
{
	flush();

	// Histogram always takes the single page. It is updated in place, so readers never see
	// a mix of old and new parts, and there is no need to maintain a chain of pages.
	while (m_steps.getCount() > MAX_STEPS || getStoredLength() > pageSize)
	{
		m_depth *= 1.25;
		compact(m_depth);
	}
}

void HistogramBuilder::store(Ods::index_histogram_page* page, unsigned pageSize) const
{
	fb_assert(getStoredLength() <= pageSize);

	UCHAR* ptr = page->hst_data;

	page->hst_rows = m_total;
	page->hst_nulls = m_nulls;
	page->hst_count = 0;

	if (!isEmpty())
	{
		for (const auto& step : m_steps)
		{
			put<float>(ptr, (float) step.rangeRows);
			put<float>(ptr, (float) step.rangeKeys);
			put<float>(ptr, (float) step.boundRows);
			put<float>(ptr, (float) step.boundKeys);
			*ptr++ = UCHAR(step.bound.length | (step.bound.truncated ? TRUNCATED_FLAG : 0));
			memcpy(ptr, step.bound.data, step.bound.length);
			ptr += step.bound.length;

			page->hst_count++;
		}
	}

	page->hst_length = (USHORT) (ptr - reinterpret_cast<UCHAR*>(page));
}


// Histogram

bool Histogram::load(const Ods::index_histogram_page* page, unsigned pageSize,
	USHORT itype, unsigned segments, bool descending)
{
	// Everything is checked against the page limits. Damaged histogram is not a reason
	// to fail the user query, it just can not be used.
	// Note: there are no steps if all entries are NULLs, but the histogram is still useful.
	if (page->hst_rows < HistogramBuilder::MIN_ROWS || page->hst_length > pageSize ||
		(!page->hst_count && page->hst_nulls != page->hst_rows))
		return false;

	m_itype = itype;
	m_segments = segments;
	m_descending = descending;
	m_total = (double) page->hst_rows;
	m_nullFraction = page->hst_nulls / m_total;
	m_rows = m_keys = 0;

	const UCHAR* ptr = page->hst_data;
	const UCHAR* const end = reinterpret_cast<const UCHAR*>(page) + page->hst_length;

	m_steps.resize(page->hst_count);

	for (auto& step : m_steps)
	{
		if (ptr + sizeof(float) * 4 + 1 > end)
			return false;

		step.rangeRows = get<float>(ptr);
		step.rangeKeys = get<float>(ptr);
		step.boundRows = get<float>(ptr);
		step.boundKeys = get<float>(ptr);

		const UCHAR length = *ptr++;
		step.bound.truncated = (length & TRUNCATED_FLAG);
		step.bound.length = length & ~TRUNCATED_FLAG;

		if (step.bound.length > HistogramKey::MAX_LENGTH || ptr + step.bound.length > end)
			return false;

		memcpy(step.bound.data, ptr, step.bound.length);
		ptr += step.bound.length;

		step.priorRows = m_rows;
		m_rows += step.rangeRows + step.boundRows;
		m_keys += step.rangeKeys + step.boundKeys;
	}

	return true;
}

int Histogram::compare(const HistogramKey& key1, const HistogramKey& key2) const
{
	return compareKeys(key1, key2, m_descending);
}

// Restore the number from its index key to interpolate inside of the step precisely.
// Bytes of a floating point number are ordered but not linear: without this decoding
// the middle of the range 1..1000000 would be about 1000.
// Only the first eight bytes are used, for INT64_KEY the rest is just the small remainder.

bool Histogram::getNumber(const HistogramKey& key, double& value) const
{
	switch (m_itype)
	{
		case idx_numeric:
		case idx_numeric2:
		case idx_sql_date:
		case idx_sql_time:
		case idx_timestamp:
			break;

		default:
			return false;
	}

	UCHAR bytes[sizeof(double)];
	unsigned count = 0;

	for (unsigned i = 0; i < key.length && count < sizeof(bytes); i++)
	{
		if (m_segments == 1 || i % GROUP_LENGTH)
			bytes[count++] = UCHAR(m_descending ? ~key.data[i] : key.data[i]);
	}

	// Trailing zeros are not stored
	while (count < sizeof(bytes))
		bytes[count++] = 0;

	if (m_itype == idx_numeric || m_itype == idx_numeric2)
	{
		// The sign bit is inverted for positive numbers and all bits for negative ones
		const bool negative = !(bytes[0] & 0x80);
		FB_UINT64 bits = 0;

		for (const auto byte : bytes)
			bits = (bits << 8) | byte;

		bits = negative ? ~bits : bits ^ (FB_UINT64(1) << 63);
		memcpy(&value, &bits, sizeof(value));

		return std::isfinite(value);
	}

	value = getBytesValue(bytes, sizeof(bytes), 0, 0);
	return true;
}

// What part of the interval between two bounds is located before the key.
// Values are assumed to be distributed uniformly inside of the step.

double Histogram::interpolate(const HistogramKey* prior, const HistogramKey& bound, const HistogramKey& key) const
{
	double low, high, value;

	if (!prior)
		return 0;

	if (!getNumber(*prior, low) || !getNumber(bound, high) || !getNumber(key, value))
	{
		const unsigned length = MIN(prior->length, bound.length);
		unsigned prefix = 0;

		while (prefix < length && prior->data[prefix] == bound.data[prefix])
			prefix++;

		const UCHAR pad = m_descending ? 0xFF : 0;
		low = getBytesValue(prior->data, prior->length, prefix, pad);
		high = getBytesValue(bound.data, bound.length, prefix, pad);
		value = getBytesValue(key.data, key.length, prefix, pad);
	}

	if (low == high)
		return 0.5;

	return MAX(0.0, MIN(1.0, (value - low) / (high - low)));
}

// Find the first step having the bound equal to the key or located after it

const HistogramStep* Histogram::find(const HistogramKey& key) const
{
	FB_SIZE_T low = 0, high = m_steps.getCount();

	while (low < high)
	{
		const FB_SIZE_T middle = (low + high) / 2;

		if (compare(m_steps[middle].bound, key) < 0)
			low = middle + 1;
		else
			high = middle;
	}

	return (low < m_steps.getCount()) ? &m_steps[low] : nullptr;
}

const HistogramKey* Histogram::getPriorBound(const HistogramStep* step) const
{
	return (step == m_steps.begin()) ? nullptr : &step[-1].bound;
}

// Key is out of the known range. Most likely it was added after the statistics was collected.

bool Histogram::isOutside(const HistogramKey& key) const
{
	return m_steps.isEmpty() || compare(key, m_steps.front().bound) < 0 || compare(key, m_steps.back().bound) > 0;
}

double Histogram::countBefore(const HistogramKey& key, bool inclusive) const
{
	const auto step = find(key);

	if (!step)
		return m_rows;

	if (compare(step->bound, key) == 0)
	{
		double rows = step->priorRows + step->rangeRows;

		if (step->boundKeys > 1)
			rows += step->boundRows / 2;		// truncated bound, exact position is unknown
		else if (inclusive)
			rows += step->boundRows;

		return rows;
	}

	double rows = step->rangeRows * interpolate(getPriorBound(step), step->bound, key);

	// Values are usually discrete, so the key itself must be counted if it is included. Otherwise
	// "BETWEEN x AND x" (e.g. a report for a single day) would be an empty range, while "= x" is not.
	if (inclusive && step->rangeKeys > 0)
		rows = MIN(rows + step->rangeRows / step->rangeKeys, step->rangeRows);

	return step->priorRows + rows;
}

double Histogram::getEqualFraction(const HistogramKey& key) const
{
	// Statistics could be outdated, thus unknown date or number is not considered as missing.
	// Use the average selectivity, i.e. the same estimation as without the histogram. But if there are only
	// a few distinct values (flags, states) then the average is a big part of the table, so limit it.
	if (isOutside(key))
	{
		const double average = m_keys ? m_rows / m_keys : 0;
		return MAX(MIN(average, getUnknownRows()) / m_total, getMinFraction());
	}

	const auto step = find(key);

	if (compare(step->bound, key) == 0)
		return step->boundRows / MAX(step->boundKeys, 1) / m_total;

	// Not a frequent value, use the average number of entries per key inside of the step.
	// If there were no keys between the bounds then the value did not exist.
	return step->rangeKeys ? step->rangeRows / step->rangeKeys / m_total : getMinFraction();
}

double Histogram::getPrefixFraction(const HistogramKey& key) const
{
	// The interval is [prefix 00 00 ..., prefix FF FF ...] regardless of the index direction

	HistogramKey lower = key, upper = key;
	lower.expand(false);
	upper.expand(true);

	double rows = 0;
	double density = 0;
	bool found = false;
	const HistogramKey* prior = nullptr;

	for (const auto& step : m_steps)
	{
		const bool matched = step.bound.length >= key.length &&
			memcmp(step.bound.data, key.data, key.length) == 0;

		const int result = matched ? 0 : memcmp(step.bound.data, key.data, MIN(step.bound.length, key.length));

		if (matched)
		{
			rows += step.boundRows;
			found = true;
		}
		else if (result > 0 && step.rangeKeys)
			density = step.rangeRows / step.rangeKeys;

		if (matched || result >= 0)
		{
			const double part =
				(!matched ? interpolate(prior, step.bound, upper) : 1.0) - interpolate(prior, step.bound, lower);
			rows += step.rangeRows * MAX(part, 0.0);
		}

		if (!matched && result > 0)
			break;

		prior = &step.bound;
	}

	// If no bound matches then assume that there is at least one such key inside the step
	if (!found)
		rows = MAX(rows, density);

	return MAX(rows / m_total, getMinFraction());
}

double Histogram::getRangeFraction(const HistogramKey* lower, bool excludeLower,
	const HistogramKey* upper, bool excludeUpper) const
{
	const double before = lower ? countBefore(*lower, excludeLower) : 0;
	const double upTo = upper ? countBefore(*upper, !excludeUpper) : m_rows;

	double rows = MAX(upTo - before, 0.0);

	// Both bounds are inside of the same group of truncated keys, their order is unknown
	if (rows == 0 && lower && upper && lower->truncated && upper->truncated && compare(*lower, *upper) == 0)
	{
		for (const auto& step : m_steps)
		{
			if (compare(step.bound, *lower) == 0)
				rows = step.boundRows / 2;
		}
	}

	// Statistics are never quite actual and new keys (dates, numbers) are usually added to the end
	// of the index. Thus half-open range beyond the known keys is not considered as empty: otherwise
	// "the last days" would be estimated as a single row until the statistics is recomputed.
	// The same is true for the closed range if any of its bounds is unknown.
	if (!lower || !upper || isOutside(*lower) || isOutside(*upper))
		rows = MAX(rows, getUnknownRows());

	return MAX(rows / m_total, getMinFraction());
}


// HistogramCache

const Histogram* HistogramCache::get(thread_db* tdbb, jrd_rel* relation, const index_desc* idx)
{
	const auto relationId = relation->getId();

	for (const auto& item : m_items)
	{
		if (item.relationId == relationId && item.indexId == idx->idx_id)
			return item.usable ? &item.histogram : nullptr;
	}

	auto& item = m_items.add();
	item.relationId = relationId;
	item.indexId = idx->idx_id;
	item.usable = idx->idx_rpt[0].idx_histogram && BTR_load_histogram(tdbb, relation, idx, item.histogram);

	return item.usable ? &item.histogram : nullptr;
}
