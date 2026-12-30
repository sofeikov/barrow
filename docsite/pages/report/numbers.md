[% set col = {} %][% for t in ["hits", "taxi", "sensors"] %][% for c in data.columns[t].columns %][% set _ = col.update({t ~ "." ~ c.name: {"bits": c.bytes * 8 / data.columns[t].rows, "plain": c.arrow * 8 / data.columns[t].rows, "c": c}}) %][% endfor %][% endfor %]
[% set shape = {} %][% for s in data.shapes.shapes %][% set _ = shape.update({s.name: s}) %][% endfor %]
[% macro bits(name) %][[ "%.1f" | format(col[name].bits) if col[name].bits >= 0.95 else "%.2f" | format(col[name].bits) ]][% endmacro %]
[% macro per(bytes) %][[ "%.0f" | format(bytes * 8 / data.shapes.rows) ]][% endmacro %]
<p class="lede">How many people were in the taxi? One, one, two, one, four. In memory, each of these answers takes 8 bytes, and 8 bytes can count up to nine quintillion. In a barrow file, a passenger count takes [[ bits("taxi.passenger_count") ]] bits. This chapter shows where the other 61 went, how to get the number back without them, and why a filter often does not need it back at all.</p>

## Small, repeated or regular

A computer likes numbers of one size. Then number 1,000 of an array is easy to find, and one instruction can add several numbers. The usual size is 64 bits, which is 8 bytes, because that is large enough for nearly everything. But the numbers in a table are rarely large in a random way. They count, they measure, they point to something, and somebody or some program wrote them down one after another. So most columns have at least one of three habits:

- **Small.** Ages, quantities and scores do not go far. Or they are large, but close to each other: all times of one day start with the same digits.
- **Repeated.** A status is nearly always "fine". A visitor's region stands in every row of that visitor.
- **Regular.** A counter goes up by one. A sensor reports every second. A price ends after two decimals.

These are real columns from the three data sets of this site, and the bits that one value takes, in memory and in a barrow file:

[% set habits = [
  ("taxi.passenger_count", "people in a taxi", "small"),
  ("taxi.pickup_datetime", "start of a trip, in milliseconds", "close to each other, and always on a full second"),
  ("hits.RegionID", "region of a visitor", "the same number many times in a row"),
  ("sensors.status", "0 means that all is well", "nearly always 0"),
  ("sensors.ts", "time of a measurement", "goes up by nearly the same step"),
  ("sensors.temperature", "degrees with few decimals", "a whole number in disguise"),
  ("sensors.noise", "random floats", "none"),
] %]
| Column | Bits in memory | In barrow | What it is | Its habit |
|---|---|---|---|---|
[% for name, what, habit in habits %]
| `[[ name ]]` | [[ "%.0f" | format(col[name].plain) ]] | [[ bits(name) ]] | [[ what ]] | [[ habit ]] |
[% endfor %]

Look at the last line first. Where there is no habit, there is nothing to save, and no trick in this chapter helps. For all others, barrow has seven **encodings**: ways to write down the same numbers with fewer bits. The word is from [chapter 1](/report/columns/), and so is the condition: a filter must be able to work with the encoded numbers. This chapter takes the seven one at a time. Which one a column gets is the question of [chapter 5](/report/choosing/).

## Bits and bytes, in two minutes

If you know why 22 is `10110`, skip this part.

A **bit** is a place that holds 0 or 1. A **byte** is 8 bits. In a decimal number, each place is worth ten times the place to its right. In a binary number, it is worth two times as much:

<div>

| 16 | 8 | 4 | 2 | 1 | |
|---|---|---|---|---|---|
| 1 | 0 | 1 | 1 | 0 | 16 + 4 + 2 = 22 |

</div>

Each new bit doubles what you can write. With 1 bit there are two numbers, 0 and 1. With 3 bits there are eight, from 0 to 7. With 7 bits there are 128, and with 17 bits 131,072. The other way round: the number of bits that a number needs is the length of its binary form, without the zeros in front. 5 is `101` and needs 3. 22 needs 5. And 0 needs none, if you agree that nothing means zero. That will be useful.

A 64-bit integer always has all 64 places. For the number 5, that is 61 zeros and then `101`.

## Eight numbers in three bytes

Take eight numbers from a column: 1003, 1001, 1006, 1000, 1004, 1001, 1007, 1002. As 64-bit integers they take 64 bytes. Two small steps make 3 bytes of them.

[% set eight = [1003, 1001, 1006, 1000, 1004, 1001, 1007, 1002] %][% set low = eight | min %]
<figure class="diagram">
<svg class="dg" viewBox="0 0 900 268" style="min-width:44rem" role="img" aria-label="Eight numbers around 1000. After subtracting 1000 they are 3, 1, 6, 0, 4, 1, 7 and 2. With 3 bits each they fill 24 bits, which are 3 bytes.">
<text class="dg-label" x="10" y="14">The numbers: 64 bytes</text>
[% for x in eight %]
<rect class="dg-box" x="[[ 10 + loop.index0 * 110 ]]" y="22" width="106" height="32" rx="5"/><text x="[[ 63 + loop.index0 * 110 ]]" y="43" text-anchor="middle">[[ x ]]</text>
[% endfor %]
<text class="dg-label" x="10" y="84">1. Subtract the smallest, [[ low ]]</text>
[% for x in eight %]
<rect x="[[ 10 + loop.index0 * 110 ]]" y="92" width="106" height="32" rx="5" style="fill:var(--e-bitpack-soft);stroke:var(--e-bitpack)"/><text x="[[ 63 + loop.index0 * 110 ]]" y="113" text-anchor="middle" style="font-weight:700">[[ x - low ]]</text>
[% endfor %]
<text class="dg-label" x="10" y="154">2. Give each one 3 bits, with no gaps</text>
[% for x in eight %]
<rect x="[[ 10 + loop.index0 * 110 ]]" y="162" width="110" height="34" style="fill:[[ "var(--e-bitpack-soft)" if loop.index0 % 2 == 0 else "color-mix(in srgb, var(--e-bitpack) 34%, var(--bg-raised))" ]]"/>
[% set at = loop.index0 %][% for b in "{:03b}".format(x - low) %]
<text x="[[ "%.1f" | format(10 + at * 110 + (loop.index0 + 0.5) * 110 / 3) ]]" y="184" text-anchor="middle" style="font-family:var(--mono);font-weight:700">[[ b ]]</text>
[% endfor %][% endfor %]
[% for b in range(3) %]
<path d="M[[ "%.1f" | format(11 + b * 880 / 3) ]] 202 v10 H[[ "%.1f" | format(9 + (b + 1) * 880 / 3) ]] v-10" style="fill:none;stroke:var(--muted);stroke-width:1.3"/><text x="[[ "%.1f" | format(10 + (b + 0.5) * 880 / 3) ]]" y="230" text-anchor="middle">byte [[ b + 1 ]]</text>
[% endfor %]
<text x="10" y="260">The third number begins in byte 1 and ends in byte 2. Nothing is wrong with that.</text>
</svg>
<figcaption>Eight numbers become eight offsets of 3 bits. To get a number back, take its 3 bits and add [[ low ]].</figcaption>
</figure>

**Step 1: subtract the smallest number.** What is left of each number is its **offset**: 3, 1, 6, 0, 4, 1, 7, 2. The smallest number itself, 1000, is stored once, beside them. This is called **frame of reference**, or **FOR** for short. All numbers are seen from one point, and from there they look small.

**Step 2: give every offset the same few bits.** The largest offset is 7, and 7 needs 3 bits. So each offset gets a field of 3 bits, and 3 is the **width**. The fields follow each other without gaps, also across the border of two bytes. This is **bit-packing**.

Why the same width for all, when 1 and 0 need less? Because of the question "what is number 6?". With one width, the answer is arithmetic. Counted from 0, field 6 begins at bit 6 × 3 = 18. Read 3 bits there, `111`, add 1000, and you have 1007. With fields of different widths, you would have to walk through all of them.

And why does a filter like it? Because the question can move, and the numbers can stay. "Which numbers are larger than 1004?" is the same as "which offsets are larger than 4?". So barrow subtracts 1000 from the constant, once, and compares the 3-bit fields with 4. [Chapter 6](/report/filters/) shows how a processor does that for many fields at once.

What does the idea cost? The offsets must be put together with shifts and an addition when somebody wants real numbers. And one bad number can spoil it. Both come up below.

::: aside How the bits really lie
The picture puts one field after another, and the highest bit first, as you would on paper. The file has the same fields with the same number of bits, in an order that suits a processor.

Modern processors have **SIMD** instructions: one instruction does the same thing to several numbers that lie side by side, in **lanes**. So barrow deals the numbers out to the lanes like cards. For widths up to 8 there are 32 lanes: number 0 goes to lane 0, number 1 to lane 1, and number 32 to lane 0 again. Inside a lane, the fields are packed as in the picture, with the lowest bit first. Then each step of the work, such as a shift or a comparison, does 32 fields at once: with one instruction on x86-64 with AVX2, and with two on an Apple M1. The unit of this pattern is a **group** of 256 numbers, and with a width of 3 it takes 256 × 3 bits, or 96 bytes.

For this chapter nothing changes. The place of each field still follows from its number and the width. The exact rule is in the [description of the format](/format/) and in [`_bp256.h`](repo:src/kernels/_bp256.h).
:::

## A width for each block

[% set order, mixed, clocks = data.numbers.widths %][% set hid = col["hits.HID"].c.encoding.split("[")[1].split("]")[0] | int %]
A table is cut into row groups of 131,072 rows. What if a whole row group had one minimum and one width? Then the width would have to fit the whole range of values, from the smallest to the largest. Neighbours are usually closer to each other than that. So barrow cuts each row group again, into 128 **blocks** of 1,024 values. Each block has a minimum and a width of its own.

The figure shows a real column, the start times of taxi trips. As a whole, the first row group needs [[ order.one.clean.width ]] bits for each value. Most of its blocks need 12 to 14.

<figure class="widget">
<div data-widget="widths"></div>
<figcaption>The width of each of the 128 blocks in one row group. Each bar is one block, and the dashed line is the width that all of them would need together. The bars are read from a barrow file. The two sizes with one width for all are computed. Switch to the shuffled rows: the values are from the same column, and the widths can no longer help. “Patches” are explained in the next section.</figcaption>
</figure>

Two things to notice. First, the order of the rows matters. With all trips of the file in random order, the first row group takes [[ (mixed.bytes / order.bytes) | x ]] as much, because now each block has trips from both months. If you can choose, sort a table before you write it, by the column that you filter most. Second, blocks do not help everywhere. In the third column, nearly all of the saving comes from something else.

Why 1,024? The number comes with the kernels, the packing loops that barrow took from [hotkernels](https://sofeikov.github.io/hotkernels/). Nobody has measured other sizes in barrow. But it is easy to see what pulls in each direction. A block needs a **header**, with its width, its smallest and its largest value. That is usually 3 to 5 bytes ([decision 10](/decisions/#n10)), so blocks must not be too small. They must not be too large either, or a single strange value spoils too many neighbours. And 1,024 unpacked numbers take 8 KB, which fits into the fastest memory of a processor. The blocks have a second use: with the smallest and the largest value of each, a filter can skip a block without looking inside. That is for [chapter 6](/report/filters/).

## Patches: when one number does not fit

Now the bad number. Take a block with ages, all below 100. They need 7 bits. Then somebody types 5,000,000 into one of the rows. The largest offset now needs 23 bits, so every field gets 23 bits, and the block is more than three times as large. One row in a thousand has done that.

The repair is a list of exceptions, the **patches**. The width stays at 7. The field of the bad number is set to 0, and its position and its true offset go into a list beside the block. A patch costs about 10 bytes: 2 for the position, up to 8 for the offset. In a full block, a width that is one bit smaller saves 1,024 bits, or 128 bytes. That pays for 12 patches.

The figure starts with such a block, and with the patches off. Switch them on.

<figure class="widget">
<div data-widget="bitpack" data-preset="outlier" data-patches="off"></div>
<figcaption>Sixteen numbers, and the bits that are stored for them. Change a number, or start from another row of numbers. The figure uses the rules of the writer with a small block, so some things are simpler than in a file: a real block has 1,024 values, and shorter ones are padded to a multiple of 256. A block with fewer than 64 values has no patches. The bits are spread over lanes. And the header of the block, a few bytes, is left out.</figcaption>
</figure>

How does the writer find the best width? It could pack each block with all 65 widths and take the smallest result. It counts instead ([`_bitpacked.c`](repo:src/kernels/_bitpacked.c)):

1. Take nine values from all over the block, and of these the one in the middle by size. For every 8th value of the block, note how many bits its distance from there has, upwards or downwards.
2. From these counts it is easy to say, for each possible range, how many values would lie outside. That gives the bytes of the fields and the patches. Take the range with the fewest bytes.
3. Go through all values once more, to get the exact minimum, width and patches for this range.

The range is cut on both sides, because bad values can be small too. Think of a column of times in which a missing time was saved as 0. Then the minimum of the fields is not 0, but the smallest *good* time, and the zeros are patches.

Patches have rules, because they also cost time. A filter compares the packed fields first, and then the patches one by one. So at most 1 value in 8 may be a patch, and patches must make the block at least 5% smaller. If not, the block stays without.

From here on, three questions come back for each encoding. What does a filter have to do? What does it cost to read one value? And which numbers are bad for it? For bit-packing with patches:

- **A filter** compares the packed fields, then the patches.
- **One value** is a search in at most 128 patches, a few bits, and an addition. The list of patches is sorted, so the search takes a few steps.
- **Bad for** numbers that use their whole range at random. Random 60-bit numbers still take 60 bits.

## Differences: numbers that rise

Here are four times: 100, 110, 121, 130. Subtract the minimum, and 0, 10, 21, 30 are left. That needs 5 bits. But you can see that something simpler is going on: it goes up by about 10 each time.

So look at the steps: 10, 11, 9. The smallest step is 9. Subtract it from each step, and 1, 2, 0 are left. That needs 2 bits. This is **DELTA**, the Greek letter for a difference. The block stores its first number, 100, the smallest step, 9, and the packed rest: 0, 1, 2, 0. The first field is always 0, because the first number has no step before it.

To come back, add up:

$$x_k = 100 + 9k + (r_0 + r_1 + \dots + r_k)$$

For $k = 2$ that is $100 + 18 + (0 + 1 + 2) = 121$. Correct.

If all steps are equal, nothing is left to store, and the width is 0. The column `seq` of the sensor data is a counter, and takes [[ bits("sensors.seq") ]] bits per value. That is the block headers, and nothing else. The times of the measurements, `ts`, go up by a step that varies a little, and take [[ bits("sensors.ts") ]].

<figure class="widget">
<div data-widget="bitpack" data-preset="times"></div>
<figcaption>The same figure, now with times that rise by about a second. Choose “FOR” under Form to see what the offsets from the minimum would take. Then try “Times with a pause”: a single long step becomes a patch, and all later numbers are right again. The simplifications are the same as above.</figcaption>
</figure>

DELTA has a price that FOR does not have. A field says nothing alone. To compare a value, or to read it, barrow must add up the fields before it. This is the reason for the blocks to be independent: each has its own first number, so barrow never adds up more than one block.

The writer therefore takes DELTA only when it is worth it. In a block that never falls, it must save at least 2 bits for each value. In a block where some number is smaller than the one before, DELTA must make the block half as large. The first rule is milder, because a filter seldom looks inside a block of rising numbers. Each block covers its own piece of the range. For "all measurements between 9 and 10 o'clock", the smallest and the largest value decide nearly every block. Only the blocks at the two ends of the hour must be added up.

- **A filter** looks at the bounds of the block first. If they do not decide, it adds up the block and compares the numbers.
- **One value** needs the fields before it in the same block, at most 1,023. barrow adds them up in groups of 256.
- **Bad for** numbers that jump. The difference of two random numbers has one bit more than the numbers.

FOR and DELTA are two forms of one encoding. The writer decides for each block, so one column can have both.

## A common divisor

The start of a taxi trip is stored in milliseconds, but the clock in the taxi only shows seconds. So all numbers end in 000. Take four times: 12,000, 15,000, 12,000 and 47,000. Minus the minimum they are 0, 3,000, 0 and 35,000, which needs 16 bits. But 1,000 divides them all. Divide, and 0, 3, 0, 35 are left. That needs 6 bits.

This is **SCALE**. The writer subtracts the minimum of the row group, and looks for the largest number that divides everything that is left, the greatest common divisor. If it is 2 or more, the quotients are bit-packed as above. For the taxi times it is 1,000. This saves about 10 bits for each value ([decision 14](/decisions/#n14)), because $2^{10}$ is about 1,000. The divisor need not be a round number: dates stored in seconds have 86,400.

- **A filter** divides its constant once. `t > 20500` becomes "quotient larger than 8.5", so 9 or more. Then it compares packed quotients.
- **One value** costs one multiplication and one addition more.
- **Bad for** columns with a single value that does not fit. One time of 12,001 in the whole row group, and the divisor is 1. There are no patches for this. Then the column is bit-packed without a divisor.

## Decimals: whole numbers in disguise

So far, all numbers were whole. What about a price of 12.34?

A **float64**, also called a double, has 64 bits as well, but not in the way of whole numbers. One bit is the sign, 11 bits are an exponent, which says how large the number is, and 52 bits are a fraction, the digits in base 2. In base 2, most prices never end, as one third never ends in base 10. So the bits are cut off somewhere. Look at two prices that are one cent apart:

```python
import struct

def bits(x):
    return f"{struct.unpack('>Q', struct.pack('>d', x))[0]:064b}"

print(bits(12.34))
print(bits(12.35))
```
```text
0100000000101000101011100001010001111010111000010100011110101110
0100000000101000101100110011001100110011001100110011001100110011
```

The first 19 bits are the same, and the rest looks like noise. This is why floats are hard. Subtracting a minimum does not help much either. If you read these bits as whole numbers, the two are so far apart that the offset needs 43 bits, for a single cent. Between 0 and 1 alone there are more than four quintillion different doubles, and a column of measurements can use any of them.

But prices do not use any of them. They have two decimals, so between 0.00 and 999.99 there are only 100,000. A person would write 12.34 as 1234 cents. **DECIMAL** does the same: it stores the whole number 1234, and once for the block, "divide by 100". The whole numbers are bit-packed with a minimum and a width, as in the sections before.

### Does it come back?

The file must give back exactly what was written, down to the last bit. That cannot be taken for granted:

```python
x = 19.99
q = round(x * 100)
print(x * 100, q, q / 100, bits(q / 100) == bits(x))
```
```text
1998.9999999999998 1999 19.99 True
```

The product is already a little wrong, because the computer rounds. The rounding to 1999 repairs it, and 1999 / 100 is 19.99 with the same 64 bits. But there is no rule that says so for every number. So the writer does not argue. For each value it makes the whole number, computes the float back, just as a reader will do it later, and compares all 64 bits. If one of them differs, this value does not get a whole number. It becomes an **exception**: its position and its 64 bits are put into a list, much like a patch.

There are three ways to come back, and each has a scale $s$:

- $q / 10^s$, for a number that somebody typed, such as 19.99.
- $q \times 10^{-s}$, for a number that a program computed as 3 × 0.1. Python shows it as 0.30000000000000004. That is not the double nearest to 0.3, so dividing 3 by 10 misses it, and multiplying finds it.
- $q \times 10^s$, for large round numbers. 1,500,000 is 15 × 100,000.

With $s$ from 0 to 18 there are 55 different ways. Type a number and see which of them work.

<figure class="widget">
<div data-widget="decimal"></div>
<figcaption>One float, its 64 bits, and the 55 ways to store it as a whole number. Try 0.333333 and then 1/3: six typed digits are fine, and a third is not. Click a × to see which bits come back wrong. The arithmetic is that of the C code. Where several ways work, the figure takes the one with the smallest whole number. A real block does not choose a way for each number: all its values share one, and the numbers for which that one fails are exceptions.</figcaption>
</figure>

The writer cannot try 55 ways on 131,072 values. It takes 60 values from six blocks, and counts for each way how many of them come back. The best four are measured on these six blocks, in bytes. Two ways are left for the row group. Each block uses the first one. Only if that fails for more than 1 value in 16, the block tries the second as well, and takes the smaller result. All this is in [`_decimal.c`](repo:src/kernels/_decimal.c).

It is worth it for real columns. `trip_distance` has two decimals and takes [[ bits("taxi.trip_distance") ]] bits, `temperature` takes [[ bits("sensors.temperature") ]].

### When it does not work

An exception costs 10 bytes, which is more than the 8 of the number itself. If more than a quarter of a block would be exceptions, or if the block would not get smaller, it is stored as plain doubles. And if that is so for the column as a whole, the writer leaves DECIMAL alone.

This is the fate of most floats that were *computed*: averages, distances from coordinates, the output of a model. All their bits are in use, and `noise` in the first table takes 64 of 64. barrow has no lossy mode. If you do not need the digits, round before you write.

A few special values are always exceptions: `NaN`, the infinities, and −0.0, which is equal to 0.0 in every comparison but has another sign bit. That is why the writer compares bits and not numbers.

- **A filter** translates its constant into a whole number. `price > 19.99` becomes "whole number 2000 or more". To be exact, barrow searches for the smallest whole number whose float passes the condition, with the same arithmetic that decodes it. Then it compares packed fields. The exceptions are compared as floats.
- **One value** is a search in the exceptions of the block, a few bits, and a division or multiplication.
- **Bad for** computed floats. And 32-bit floats never get this encoding. barrow reads their 32 bits as a whole number, and gives that to the other encodings.

::: note Not the decimal type
Databases and Arrow also have a *type* called decimal, for exact amounts of money. The encoding in this section is something else: a way to store ordinary floats. A column of the type decimal is easier. 12.34 with two digits behind the point *is* the whole number 1234, so barrow stores that, and the encodings for whole numbers do the rest. There are no exceptions, and nothing is rounded ([decision 82](/decisions/#n82)). The sum of such a column is exact too, and in our measurement it took less time than the sum of the same prices as floats.
:::

## When numbers repeat

Packing makes each value small. If the same value comes again and again, it is better not to store it again at all. There are three encodings for this.

### Runs

Take nine numbers: 5, 5, 5, 5, 8, 8, 5, 5, 5. A **run** is a stretch of equal neighbours, and here are three of them. **RLE**, for run-length encoding, stores the value of each run and where it ends:

<div>

| Run | Value | Ends before row |
|---|---|---|
| 1 | 5 | 4 |
| 2 | 8 | 6 |
| 3 | 5 | 9 |

</div>

Rows are counted from 0 here. Why the ends, and not the lengths 4, 2, 3? Because of the question "what is in row 5?". The ends are sorted. So the first end above 5 can be found quickly by halving the list, and it is 6: run 2, value 8. With lengths, you would have to add them up from the start.

The two lists are columns of numbers again. The ends always rise, so they are a good case for DELTA. The values get what fits them. Such a column inside a column is called a **kid**.

The web data has many columns like this, because the rows of one visitor stand together. A `RegionID` takes [[ bits("hits.RegionID") ]] bits in place of 32.

- **A filter** tests each run once, and then marks all rows of the runs that pass.
- **One value** is a search for the run. A small index says where the runs of each block begin, so the search stays inside one block.
- **Bad for** columns without neighbours that are equal. barrow considers runs only if there are at most half as many runs as rows.

### One frequent value

An error code is 0 in nearly every row: 0, 0, 0, 7, 0, 0, 0, 0, 9, 0. **SPARSE** stores the frequent value once, 0, and a list of the others: 7 in row 3, and 9 in row 8. Here are the positions 3, 8 and the values 7, 9, again two kids with encodings of their own. The `status` of the sensors takes [[ bits("sensors.status") ]] bits per row, although 1 row in 500 has another value than 0.

- **A filter** tests the frequent value once, and marks all rows or none. Then it corrects the rows in the list.
- **One value** is a search for the row in the positions of its block. If it is not there, it is the frequent value.
- **Bad for** columns in which no value fills at least half of the rows.

### One value

If all rows of a row group are equal, **CONST** stores the value, and nothing for the rows. Such a column takes [[ shape["One value everywhere"].bytes ]] bytes for 131,072 rows. This sounds like a rare case, but wide tables are full of columns that somebody planned and nobody used. A filter tests one value, and the answer holds for the whole row group.

## A dictionary of numbers

Some numbers are large, scattered, and few. Postal codes are like this: 90210, 10001, 90210, 60614, 10001, 10001. Between the smallest and the largest are 80,000 numbers, so an offset takes 17 bits. But only three different codes are used.

[Chapter 1](/report/columns/) had a **dictionary** for texts: each different value once, sorted, and for each row the place in this list, its **code**. **DICT** does the same for numbers. The entries are 10001, 60614 and 90210. The rows are 2, 0, 2, 1, 0, 0, and need 2 bits each. The codes are a kid. They are usually bit-packed, but they can also have runs.

**Why sorted?** Because then the codes have the same order as the numbers. `zip >= 60000` is true for the entries from 60614 on, so it is the same as `code >= 1`. A comparison of numbers stays a comparison of codes, on packed fields. In a dictionary without order, the entries that pass could be anywhere, and each code would have to be looked up in a table. The order has a second use. Each packed block knows its smallest and largest code. Because the codes are in order, these stand for the smallest and largest number of the block. So a filter can skip blocks here too.

For floats there is a small print. They are sorted by their bits. For positive numbers that is the same order, and negative ones come after them, in reverse. So barrow tests each entry of a dictionary of floats once. If the entries that pass are neighbours, it goes on with a range of codes, as before.

A dictionary belongs to one row group, and has at most 65,536 entries. So a code never needs more than 16 bits. In the first row group of the taxi file, `fare_amount` has [[ col["taxi.fare_amount"].c.encoding.split("[")[1].split("]")[0] ]] different fares. It is a float with two decimals, so DECIMAL would work too. But a few hundred fares need fewer bits as codes than as numbers of cents, and the writer takes the dictionary. The column takes [[ bits("taxi.fare_amount") ]] bits per value.

- **A filter** looks up its constant in the sorted entries, once, and compares codes.
- **One value** is a code, and then a look into the list of entries. The list is unpacked as a whole when the column of this row group is first used.
- **Bad for** columns with many different values. The entries must be stored too. `HID` in the web data has [[ hid | n ]] different values in its first row group. That is just below the limit, and the writer still takes a dictionary. Most of the other row groups have more than 65,536, and are bit-packed.

## Nulls keep their place

A **null** says that there is no value. It is not 0, so it must be stored somewhere. barrow keeps one more bit for each row, 1 for a value and 0 for a null. These bits are the **validity** of the column. It is stored for each block. If a block has no nulls, or only nulls, one byte says so. Only a block with both has its 1,024 bits, which are 128 bytes. If a column has no null at all, not even that is stored.

And what is in the numbers at the place of a null? You could leave the place out. That is smallest, but then row 1,000 is no longer value 1,000. To find it, you would have to count how many nulls come before it, for each lookup. barrow keeps the place, and fills it with the value before:

<div>

| Row | 0 | 1 | 2 | 3 | 4 |
|---|---|---|---|---|---|
| Written | 7 | null | null | 9 | null |
| Stored number | 7 | 7 | 7 | 9 | 9 |
| Validity | 1 | 0 | 0 | 1 | 0 |

</div>

Why the value before, and not 0? Because 0 might be far away from the others, and would make the block wider. The value before never does that. It does not end a run, and for DELTA it is just a step of 0. If the first rows are null, they get the first value that comes. A filter works on the stored numbers as if nothing were special, and in the end the rows with validity 0 are taken out.

The cost: in a column that is mostly null, the places still take space, though runs or SPARSE make it little. [Decision 12](/decisions/#n12) has the reasoning.

## The small lists beside the numbers

Around the packed bits there are many short lists: the smallest value of each block, the distance from there to the largest, the number of patches, the offsets of the patches. They should be small too, but it is not worth packing them by the bit. barrow stores each of these as a **narrow array**. That is the first idea of this chapter once more, in whole bytes. Subtract the minimum, and use 0, 1, 2, 4 or 8 bytes for each number, whatever is enough. For example, 1000, 1003, 1001 become "1000, one byte each" and the bytes 0, 3, 1. If all are equal, there are 0 bytes for each.

The same form is also an encoding for whole columns, called **RAW**. It is used when nothing smaller is worth it. For floats that nothing helps, RAW is just their 64 bits.

## Twelve columns, measured

How much does each idea save, and on what? The figure has twelve columns of 131,072 numbers, one row group each. They are made by a program, so that each shows one habit. The bars are real sizes, from files that were written with one encoding at a time.

<figure class="widget">
<div data-widget="shapes"></div>
<figcaption>Pick a column. Its dots are the first 1,024 values, from the smallest at the bottom to the largest at the top. An encoding that is not listed does not fit this column, or the writer found plain packing or whole bytes to be smaller. Bit-packing was allowed beside each encoding, for the lists inside it. Try “Small numbers with a few huge ones” to see what patches do, and “Random floats” to see where all ideas end.</figcaption>
</figure>

Some of these are worth a look:

- **Small numbers with a few huge ones** take [[ per(shape["Small numbers with a few huge ones"].bytes) ]] bits, as the small numbers alone do. Without patches, only a third of the blocks would keep their 7 bits. The others have at least one huge number, and would need up to 40.
- **Times on full seconds** need [[ per(shape["Times on full seconds"].alone.bitpack.bytes) ]] bits as offsets, and [[ per(shape["Times on full seconds"].bytes) ]] with the divisor.
- **Large ids** differ only in how many there are. A thousand different ones fit a dictionary, and take [[ per(shape["Large ids, few different"].bytes) ]] bits each: 10 for the code, and the rest for the entries. If all are different, they take [[ per(shape["Large ids, all different"].bytes) ]].

You can do the same with your own columns. `sizes()` gives the bytes of each column, and `describe()` says how each row group is stored. Here `[0]` takes the first:

```python
import numpy as np
import pyarrow as pa
import barrow as bw

n = 100_000
rng = np.random.default_rng(1)
table = pa.table({
    "age": rng.integers(0, 100, n),
    "time": 1_700_000_000_000 + np.cumsum(rng.integers(997, 1004, n)),
    "day": 86_400 * rng.integers(0, 365, n),
    "price": np.round(rng.uniform(0, 100, n), 2),
    "shop": np.repeat(rng.integers(0, 1 << 40, n // 50), 50),
    "error": np.where(rng.random(n) < 0.001, 500, 0),
    "user": rng.choice(rng.integers(0, 1 << 60, 300), n),
    "noise": rng.normal(size=n),
})
bw.write_table(table, "numbers.brw")

f = bw.open("numbers.brw")
for name, size in f.sizes().items():
    print(f"{name:6} {size * 8 / n:6.2f} bits  {f.describe(name)[0]}")
```
```text
age      7.02 bits  bitpack<for:7.0>
time     3.09 bits  bitpack<delta:3.0>
day      9.04 bits  scale[86400](bitpack<for:9.0>)
price   14.06 bits  decimal
shop     0.84 bits  rle[2000](bitpack<delta:0.0>, bitpack<for:40.0>)
error    0.04 bits  sparse[87](raw32, const)
user     9.24 bits  dict[300](bitpack<for:9.0>, raw64)
noise   64.00 bits  raw64
```

Read `shop` like this: 2,000 runs. Their ends are packed as differences, with 0 bits each, because all runs have the same length. Their values are packed with 40 bits each. In brackets are the kids.

## What they have in common

Here are all of them side by side:

| Encoding | What it stores | A filter | One value | Bad for |
|---|---|---|---|---|
| **FOR** | offsets from the minimum of the block | compares packed offsets | reads one field | numbers that use their whole range |
| **DELTA** | differences, minus the smallest | bounds first, then adds up the block | adds up inside the block | numbers that jump |
| **SCALE** | offsets divided by a common divisor | divides the constant, compares packed quotients | one field, times the divisor | one value that breaks the divisor |
| **DECIMAL** | floats as whole numbers with a scale | translates the constant, compares packed numbers | one field, times or by a power of ten | computed floats, 32-bit floats |
| **RLE** | values and ends of runs | tests each run once | finds the run | neighbours that differ |
| **SPARSE** | a frequent value and the others | tests it once, then the others | finds the row in a list | no value in half of the rows |
| **CONST** | one value | one test | nothing to find | anything else |
| **DICT** | sorted entries and packed codes | translates the constant, compares codes | a code, then an entry | many different values |

Two properties run through the table. For numbers, barrow uses only encodings that have them.

**A filter runs on the packed form.** It translates its constant, and leaves the numbers as they are. DELTA is the main exception: its blocks are added up first, unless their bounds have already decided. A list of constants (`IN`) can be another: DECIMAL is unpacked for it.

**Any value can be found without decoding those before it.** This is what a general compressor cannot offer. But it is worth saying exactly how far it holds:

- When a column of a row group is used for the first time, barrow reads all its bytes once, to compare a [checksum](/report/trust/). You can switch that off.
- It then unpacks the small parts: the headers of the blocks, the patches, the ends of runs, and the entries of a dictionary. The packed fields stay as they are.
- After that, one value costs a little arithmetic, and sometimes a search in a short sorted list that belongs to its block. Only DELTA adds up values that come before, and never more than the 1,023 in the same block.

So a lookup is cheap once the column is open, and the first one pays for the opening. [Chapter 9](/report/rows/) is about such lookups.

::: takeaway What to remember
Numbers in tables are small, repeated or regular. Store what is left when you take the habit away, give each block its own few bits, and put the numbers that do not fit on a list. Then the question can be moved to the numbers, and the numbers can stay where they are.
:::

Texts have habits as well, but they are of another kind. That is the [next chapter](/report/strings/).
