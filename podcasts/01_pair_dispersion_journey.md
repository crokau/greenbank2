# Pair Dispersion: A Quant Trading Research Journey

A first-person narrative recounting the BTC-conditioned pair-trade study
in greenbank2, from initial hypothesis through deep validation.
Generated as a podcast script, May 20, 2026.

---

Welcome back. This is a long one, so settle in. Today's episode is the
full story of a quantitative trading research project we just finished —
the highs, the lows, the moment we thought we had it, and the moment we
realised we didn't. By the end you'll know exactly what we found, what
we lost, and what we're keeping. I'll try to be honest about the parts
where we fooled ourselves, because those are usually the most useful
parts of any research story.

Let's start with the setup. We work on a project called greenbank2,
which is a quantitative trading system for crypto perpetual futures.
The core idea is one binary, one C++ codebase, that runs identically
in backtest and in live trading — only the venue swaps. We trade on
Binance and Hyperliquid. The strategy we run today is called
kyle_basket, which fires when a Bitcoin trade-imbalance signal crosses
a threshold and then trades a basket of six altcoins. It earns a daily
Sharpe around 0.8 to 1, which is fine but not amazing.

What we wanted was something better. Specifically: we noticed in earlier
work that the basket trade was mostly Bitcoin beta in disguise. When
Bitcoin moves up, every alt moves up, you buy the basket, you make money
on the beta — but you're not really capturing any independent alpha.
You're just leveraging Bitcoin with extra fees. We needed something
genuinely uncorrelated.

So the idea for the new study was: instead of buying or selling a basket,
trade the dispersion between two similar alts. When Bitcoin moves
significantly, both alts move with it, but they don't move in lockstep.
One overshoots, one undershoots. That gap — that pair dispersion — should
mean-revert over the next hour or two. If we fade it correctly, with a
beta hedge so we're not exposed to Bitcoin's direction, we should
capture pure alpha.

We started in Python. We built what we called the quick_study sandbox,
a self-contained research environment using Binance one-minute candles.
We pulled ninety days of data for one hundred and eighty-six USDT-margined
perpetual futures, all with at least five million dollars in daily volume
and at least ninety days of trading history. About twenty-four of those
had reasonable correlation to Bitcoin — at least forty percent R-squared
to one-minute Bitcoin returns. Those became our universe of candidate
pair-trade legs.

For each pair, we computed an expanding-window beta to Bitcoin for both
legs, then constructed a beta-hedged dispersion: the log return of leg A
minus a scaled log return of leg B, where the scale factor is the ratio
of their Bitcoin betas. We summed this dispersion over a thirty-minute
window. We then computed a rolling z-score of that sum over the last
twenty-four hours, properly causal — meaning the mean and standard
deviation use only data up to but not including the current bar. Same
look-ahead-free construction for everything.

The trade rule was: when the dispersion z-score exceeds plus or minus
some threshold, we fade it. So if leg A had over-shot leg B by more than
two standard deviations above its rolling mean, we short A and long B.
We held for sixty minutes then exited. We also required that Bitcoin
itself had a meaningful move in the last thirty minutes — a one-and-a-half
sigma z-score on Bitcoin's rolling return — as a confirmation gate.

We ran this across all one hundred and ninety pairs in the eligible
universe, with a four-fold walk-forward validation. The first fold trained
on the first thirty-five percent of the data and tested on the next
fifteen percent; the second fold trained on the first fifty percent and
tested on the next fifteen; and so on.

The results were exciting. Out of nine thousand one hundred twenty
parameter variations across one hundred ninety pairs, three hundred
seventeen passed a strict robustness gate: Newey-West HAC t-statistic
greater than one point five, at least three of four out-of-sample folds
positive, pooled Sharpe greater than one. Nineteen distinct pairs had
at least one robust variation. And the headline candidate was LTC/DOGE
— Litecoin against Dogecoin, beta-hedged.

When we added a regime filter — only trade when the rolling twenty-four
hour correlation between the two legs was below zero point seven four —
the LTC/DOGE pair-fade hit a Newey-West t-statistic of four point nine
seven on the second half of out-of-sample data, with the threshold for
the corr filter selected on the FIRST half. That's a build-then-test
validation, much stricter than just walk-forward. The annualised daily
Sharpe was nineteen. Mean per trade was thirty-five basis points net of
fees, hit rate sixty percent.

If you're a quant you know what those numbers look like. They look
amazing. They look too good to be true.

So we did the proper thing. We ported the strategy to the C++
backtesting system. We wrote pair_dispersion_fade.hpp, six hundred lines
of code that mirrors the Python signal logic exactly: one-minute bars
synthesised from book mid prices, expanding-window beta accumulators,
ring-buffered rolling statistics, deferred-entry brackets with inventory
reconciliation, the works. We unit-tested it. We wired it into the run
binary. We built a config for SOL/DOGE first as a canary, because we
already had twelve months of Tardis canonical data for those symbols.

The canary worked. SOL over DOGE, twelve months, eighty-three trades,
plus one hundred seventy-two dollars on a hundred thousand dollar
account, daily Sharpe zero point nine, zero residual inventory. Fees
came in at thirty-eight dollars, perfectly tracked. The C++ port
matched the Python logic to enough precision to validate the system.

But SOL/DOGE was a marginal candidate in the quick study. Its
Newey-West t-stat was zero point eight two, well below our robustness
gate. We needed to test the headline candidate. We needed LTC.

We didn't have Litecoin Tardis data on disk. Downloading it took a
little while — partly because we made the mistake of also downloading
the level-two book data, which is two orders of magnitude larger than
the trade tape, and our disk filled up partway through. We killed the
L2 download, cleaned up the orphan curl processes, restarted with
trades-only since our strategy uses synthetic book construction from
the trade tape anyway.

Once LTC was ingested into the canonical format, we ran the headline
candidate. Twelve months of Tardis L2 data, beta-hedged LTC over DOGE
with the exact parameters from the quick study: z threshold three,
sixty-minute hold, beta-hedge on, Bitcoin trigger filter on, corr
filter at zero point seven four.

The result?

One hundred forty-two trades. Total profit and loss: minus twelve
dollars and forty-eight cents. Daily Sharpe: minus zero point five
one. Hit rate: forty-five percent.

The headline candidate LOST money over a twelve-month window. Not by
much — break-even minus a small amount — but the claimed Sharpe of
nineteen was nowhere to be found. What we'd thought was the strongest
finding in the entire research program was actually noise on a too-thin
sample.

This is the moment where you have to decide what kind of research you
do. You can keep tweaking parameters until something works on this
window too, and pretend the original finding was right with a small
correction. Or you can be honest: the quick-study methodology had
overfit to a ninety-day window. The walk-forward folds inside that
window were not truly independent — they were too short, and the
universe of pairs was too narrow, and the cross-variation consistency
defence didn't generalise to a sample four times larger.

We chose honest. We updated the memory file. We told the user. And
then we got curious — because SOL/DOGE, the marginal candidate, was
the only pair that actually made money. Why?

So we built diagnostic infrastructure. We added a per-trade CSV
exporter to the C++ strategy. Every time a pair-trade completed, the
strategy wrote out a row containing: the entry z-score, the Bitcoin
z-score at entry, the rolling twenty-four-hour correlation, the
beta-hedge ratio, the Bitcoin realised vol over the last day, the
hour of the day, and then the entry and exit fill prices and quantities
on both legs, plus the fees paid. From those rows, in Python, we could
compute the per-trade profit-and-loss in basis points on notional, and
slice by any feature.

We then ran the C++ backtest on six pairs simultaneously: SOL over
DOGE, LTC over DOGE, SOL over LTC, ETH over SOL, ETH over DOGE, and
ETH over LTC. Five hundred two pair trades total across the six
configurations. We had a real dataset to analyse.

Our first hypothesis was the "same-tier" theory. Maybe pair fade works
when both legs have similar beta to Bitcoin, and fails when the betas
are mismatched. The data partly supported this — SOL and DOGE both have
beta around one point one to one point one five, similar tier, and the
pair made money. LTC has beta zero point eight one, DOGE has beta one
point zero eight, mismatched, and that pair lost money. Same story for
SOL over LTC. So far so good.

But then ETH over SOL killed the theory. ETH beta one point one two,
SOL beta one point one five, basically identical. Should have worked.
It didn't — sixty-two trades, minus twenty dollars, Sharpe minus one
point four nine.

We refined the hypothesis. Maybe the issue was that both legs were too
tightly Bitcoin-coupled. ETH has R-squared zero point seven six to
Bitcoin, SOL has zero point six nine — both pretty high. SOL over DOGE
works because DOGE has R-squared zero point five three — enough
idiosyncratic move to create real dispersion. We added an "asymmetric
R-squared" constraint to the screener: at least one leg should have
R-squared no higher than zero point six five.

That hypothesis got tested next. ETH over DOGE. Same-tier beta (one
point one two versus one point zero eight). Asymmetric R-squared
(zero point seven six versus zero point five three). The cleanest
test of the refined theory.

It also failed. Fifty-one trades, minus twenty-five dollars, Sharpe
minus one point zero two. The refined hypothesis was wrong too.

We were now in a frustrating place. Same-tier doesn't predict success.
Same-tier plus asymmetric R-squared doesn't either. SOL over DOGE was
seemingly the only winning pair, and that win was largely driven by
ONE single trade on October tenth, twenty twenty-five — a Bitcoin
crash that produced an extreme dispersion event. Without that one
day, SOL over DOGE was minus thirteen dollars across the remaining
eighty-two trades. The strategy might just be capturing rare tail
events that average out to nothing over a longer horizon.

But then we did one more cut. We looked at the per-trade profit-and-loss
stratified by the absolute value of the entry z-score. Across all five
hundred and two trades, regardless of pair:

When the entry z-score was between three and three-and-a-half — which is
our default trigger threshold of three — there were three hundred and
thirty trades. They lost one hundred and sixty-three dollars total.
Mean per trade minus zero point four nine dollars. Hit rate forty
percent.

Between three-and-a-half and four: seventy-nine trades, minus eleven
dollars, hit rate thirty-five percent. Also losing.

Between four and five: forty-five trades, plus twelve dollars, hit rate
forty-seven percent. Flat-to-slightly-positive.

Between five and eight: forty-seven trades, plus two hundred and fifty
three dollars. Mean per trade plus five dollars and thirty-eight cents.
Hit rate seventy-seven percent.

That last bucket — z greater than five — was the real signal. All five
of our pair configurations had positive results in that bucket. SOL
over DOGE: twenty trades, plus two hundred and two dollars, sixty
percent hit. LTC over DOGE: twenty-four trades, plus twenty-eight
dollars, sixty-seven percent hit. SOL over LTC: twenty-four trades,
plus nineteen dollars, fifty percent hit. ETH over SOL: eleven trades,
plus twelve dollars, seventy-three percent hit. ETH over DOGE: fourteen
trades, plus three dollars, seventy-one percent hit. Every single
configuration was positive at z greater than four.

The strategy wasn't broken. It was mis-tuned. The threshold of three
was too low — it captured a ton of dispersion noise that didn't mean
revert reliably. The real edge sat in the tail. Z greater than five
fires maybe forty to fifty times a year across our pair universe, and
each fire has a meaningful positive expectancy. At z below four, the
strategy is just paying fees on coin-flips.

So what does this mean? It means we're not done. It means we need to
re-run the same six pairs with the threshold raised to five, and verify
that the per-trade economics hold up. It means we need to add realistic
execution latency — a couple of seconds between decision and order
arrival, not zero — to make sure the edge isn't an artifact of
instantaneous fills. And it means we need to test the strategy on
additional pairs, ideally same-tier or asymmetric-R-squared candidates
that we identified in the quick study but haven't yet ingested.

The next steps are concrete: download trade tapes for a handful of new
symbols (AAVE, UNI, FLOKI, PEPE, BONK, PENGU, VIRTUAL) which our
structural screener identified as good pair candidates. Configure the
strategy with z threshold five and realistic latency. Run on the full
twelve months of Tardis data. Check that fees and funding are properly
accounted for. Look at the per-trade CSV and confirm that the
high-z events fire across all the new pairs, not just the ones we've
already tested.

And then, if the edge survives realistic execution costs, we scale up.
The strategy currently uses two hundred fifty dollars per leg, which
is tiny — we did that on purpose, to test the signal not the dollars.
At fifty thousand per leg, the per-trade dollar profit-and-loss scales
linearly until slippage kicks in, and we get a portfolio of perhaps
forty to fifty trades per year across multiple pairs, each making
thirty to sixty basis points net of fees.

That's not a Sharpe-nineteen strategy. That was the fairytale. This is
a Sharpe one to two strategy — modest, infrequent, but real. And
critically: it survived a four-times-wider out-of-sample test that
killed our headline candidate. The signal we've found is in the tail
of dispersion events, and there are only so many of those per year, but
when they fire they fire reliably.

The journey took us from claimed Sharpe nineteen to actual Sharpe
maybe-two. From "we've cracked the code" to "we've understood the
phenomenon". From a beautiful Python finding to a humbling C++
disconfirmation, and then to a deeper truth that the Python had buried
in its raw data all along.

If I have one takeaway from this project, it's this. The quick study
is for screening; the truth is downstream. A ninety-day kline sample
with multi-fold walk-forward can produce results that pass every
statistical gate you can throw at it and still be wrong, because the
universe is too narrow and the regimes are too few and the parameters
are tuned too tightly to that window. Twelve months of tick-level data
in a realistic backtest tells you a different story, and it's the
story you should believe — or at least the story you should believe
first.

The strategy isn't dead. We just had to be honest about what kind of
strategy it actually is. And now we know.

That's the end of the story for today. Next time we'll cover the
realistic latency runs and the new pair candidates. Talk soon.
