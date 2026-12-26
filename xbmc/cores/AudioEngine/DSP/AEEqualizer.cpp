/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEEqualizer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <numeric>
#include <utility>

namespace
{
constexpr double PI = 3.14159265358979323846;
constexpr unsigned int BLOCK = 256;
constexpr unsigned int FADE_MS = 20;
constexpr double DESIGN_RATE = 44100.0; // of the presets from AutoEq
constexpr double LOWEST_FREQUENCY = 10.0; // that counts for the headroom: sound effects go below 20

bool IsSame(const std::shared_ptr<const AEEqualizerConfig>& a,
            const std::shared_ptr<const AEEqualizerConfig>& b)
{
  return a == b || (a && b && *a == *b);
}

/*!
 * \brief Whether one filter is only a small step away from another, as a slider makes them. After
 * a larger one, what the filter remembers does more harm than good.
 */
bool IsClose(const AEEqualizerBand& a, const AEEqualizerBand& b)
{
  const auto isNear = [](double x, double y) { return x < 1.25 * y && y < 1.25 * x; };
  return a.type == b.type && a.octaves == b.octaves && isNear(a.frequency, b.frequency) &&
         isNear(a.width, b.width) && std::fabs(a.gain - b.gain) < 3.0;
}

/*!
 * \brief The gain of a filter, squared, as a function of the frequency.
 *
 * The usual polynomials in sin^2(w/2): exact, and quick once that is known.
 */
struct Power
{
  Power(double b0, double b1, double b2, double a1, double a2)
    : n0((b0 + b1 + b2) * (b0 + b1 + b2)),
      n1((b0 - b1 + b2) * (b0 - b1 + b2)),
      n2(-16.0 * b0 * b2),
      d0((1.0 + a1 + a2) * (1.0 + a1 + a2)),
      d1((1.0 - a1 + a2) * (1.0 - a1 + a2)),
      d2(-16.0 * a2)
  {
  }

  static double Position(double frequency, double sampleRate)
  {
    const double sn = std::sin(PI * frequency / sampleRate);
    return sn * sn;
  }

  double At(double position) const
  {
    const double rest = 1.0 - position;
    // Where nothing gets through, rounding can leave a little less than 0.
    return std::max(rest * n0 + position * (n1 + rest * n2), 0.0) /
           (rest * d0 + position * (d1 + rest * d2));
  }

  double n0, n1, n2, d0, d1, d2;
};

struct ChannelName
{
  const char* name;
  AEChannel channel;
  AEChannel substitute; //!< in a layout without it
};

constexpr std::array<ChannelName, 9> CHANNEL_NAMES{{
    {"L", AE_CH_FL, AE_CH_NULL},
    {"R", AE_CH_FR, AE_CH_NULL},
    {"C", AE_CH_FC, AE_CH_NULL},
    {"LFE", AE_CH_LFE, AE_CH_NULL},
    {"RL", AE_CH_BL, AE_CH_SL},
    {"RR", AE_CH_BR, AE_CH_SR},
    {"RC", AE_CH_BC, AE_CH_NULL},
    {"SL", AE_CH_SL, AE_CH_BL},
    {"SR", AE_CH_SR, AE_CH_BR},
}};

/*!
 * \brief The number of \p channel: they count in the order of a WAVE file, which AEChannel follows
 * up to the side channels.
 */
unsigned int GetNumber(const CAEChannelInfo& layout, AEChannel channel)
{
  unsigned int number = 1;
  for (unsigned int i = 0; i < layout.Count(); ++i)
    number += layout[i] < channel ? 1 : 0;
  return number;
}

/*!
 * \brief Whether filters for the back pair have a place in \p layout. HDMI sends the only pair of
 * 5.1 sound to the side speakers of a 7.1 system, whatever its name is. So those for the back may
 * stand in for missing ones for the side, but not come on top of them. One for the side that is
 * switched off is not missing: the others would suddenly play instead.
 */
bool HasPlaceForBack(const AEEqualizerConfig& config, const CAEChannelInfo& layout)
{
  const auto isForSide = [](const auto& entry)
  {
    return std::any_of(entry.channels.begin(), entry.channels.end(),
                       [](const std::string& name) { return name == "SL" || name == "SR"; });
  };
  return (layout.HasChannel(AE_CH_BL) && layout.HasChannel(AE_CH_SL)) ||
         (std::none_of(config.channelPreamps.begin(), config.channelPreamps.end(), isForSide) &&
          std::none_of(config.bands.begin(), config.bands.end(), isForSide));
}

/*!
 * \brief The positions in \p layout of the channels \p names selects. A name that is not in the
 * layout selects nothing, except that the side and the back pair stand in for each other.
 * \param hasBack see \ref HasPlaceForBack
 */
std::vector<bool> SelectChannels(const AEEqualizerChannels& names,
                                 const CAEChannelInfo& layout,
                                 bool hasBack)
{
  std::vector<bool> selected(layout.Count(), names.empty());
  for (const std::string& name : names)
  {
    if (!hasBack && (name == "RL" || name == "RR"))
      continue;
    const auto known = std::find_if(CHANNEL_NAMES.begin(), CHANNEL_NAMES.end(),
                                    [&](const ChannelName& entry) { return entry.name == name; });
    for (unsigned int i = 0; i < layout.Count(); ++i)
    {
      const bool isMeant =
          known != CHANNEL_NAMES.end()
              ? layout[i] ==
                    (layout.HasChannel(known->channel) ? known->channel : known->substitute)
              : GetNumber(layout, layout[i]) == std::strtoul(name.c_str(), nullptr, 10);
      selected[i] = selected[i] || isMeant;
    }
  }
  return selected;
}

/*!
 * \brief Solve \p matrix * x = \p right, by elimination. The matrix is symmetric and positive.
 */
template<size_t N>
std::array<double, N> Solve(std::array<std::array<double, N>, N> matrix,
                            std::array<double, N> right)
{
  for (size_t row = 0; row < N; ++row)
  {
    for (size_t below = row + 1; below < N; ++below)
    {
      const double factor = matrix[below][row] / matrix[row][row];
      for (size_t column = row; column < N; ++column)
        matrix[below][column] -= factor * matrix[row][column];
      right[below] -= factor * right[row];
    }
  }

  std::array<double, N> x;
  for (size_t row = N; row-- > 0;)
  {
    x[row] = right[row];
    for (size_t column = row + 1; column < N; ++column)
      x[row] -= matrix[row][column] * x[column];
    x[row] /= matrix[row][row];
  }
  return x;
}
} // unnamed namespace

/*
 * The filters are those of Robert Bristow-Johnson's "Cookbook formulae for audio EQ biquad filter
 * coefficients", which Equalizer APO, AutoEq and Room EQ Wizard use as well. The first-order ones
 * are made the same way, with the bilinear transform.
 */
bool CAEEqualizer::MakeFilter(const AEEqualizerBand& band, unsigned int sampleRate, Filter& filter)
{
  using Type = AEEqualizerBand::Type;

  // Nothing is left to filter at or above half the sample rate, where the formulas break down.
  if (!band.enabled || !(band.frequency > 0.0) || band.frequency >= sampleRate / 2.0)
    return false;

  const double w = 2.0 * PI * band.frequency / sampleRate;
  const double sn = std::sin(w);
  const double cs = std::cos(w);
  const double a = std::pow(10.0, band.gain / 40.0);
  // The limit keeps a wide band close to half the sample rate from overflowing.
  const double alpha =
      band.octaves ? sn * std::sinh(std::min(std::log(2.0) / 2.0 * band.width * w / sn, 100.0))
                   : sn / (2.0 * band.width);
  const double beta = 2.0 * std::sqrt(a) * alpha;

  double b0, b1, b2;
  double a0 = 1.0 + alpha;
  double a1 = -2.0 * cs;
  double a2 = 1.0 - alpha;
  switch (band.type)
  {
    case Type::LOW_PASS:
      b1 = 1.0 - cs;
      b0 = b2 = b1 / 2.0;
      break;
    case Type::HIGH_PASS:
      b1 = -(1.0 + cs);
      b0 = b2 = (1.0 + cs) / 2.0;
      break;
    case Type::FIRST_ORDER_LOW_PASS:
      b0 = b1 = sn;
      b2 = a2 = 0.0;
      a0 = sn + (1.0 + cs);
      a1 = sn - (1.0 + cs);
      break;
    case Type::FIRST_ORDER_HIGH_PASS:
      b0 = 1.0 + cs;
      b1 = -b0;
      b2 = a2 = 0.0;
      a0 = sn + (1.0 + cs);
      a1 = sn - (1.0 + cs);
      break;
    case Type::BAND_PASS:
      b0 = alpha;
      b1 = 0.0;
      b2 = -alpha;
      break;
    case Type::NOTCH:
      b0 = b2 = 1.0;
      b1 = a1;
      break;
    case Type::ALL_PASS:
      b0 = a2;
      b1 = a1;
      b2 = a0;
      break;
    case Type::LOW_SHELF:
      b0 = a * ((a + 1.0) - (a - 1.0) * cs + beta);
      b1 = 2.0 * a * ((a - 1.0) - (a + 1.0) * cs);
      b2 = a * ((a + 1.0) - (a - 1.0) * cs - beta);
      a0 = (a + 1.0) + (a - 1.0) * cs + beta;
      a1 = -2.0 * ((a - 1.0) + (a + 1.0) * cs);
      a2 = (a + 1.0) + (a - 1.0) * cs - beta;
      break;
    case Type::HIGH_SHELF:
      b0 = a * ((a + 1.0) + (a - 1.0) * cs + beta);
      b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * cs);
      b2 = a * ((a + 1.0) + (a - 1.0) * cs - beta);
      a0 = (a + 1.0) - (a - 1.0) * cs + beta;
      a1 = 2.0 * ((a - 1.0) - (a + 1.0) * cs);
      a2 = (a + 1.0) - (a - 1.0) * cs - beta;
      break;
    case Type::PEAKING:
    default:
      b0 = 1.0 + alpha * a;
      b1 = a1;
      b2 = 1.0 - alpha * a;
      a0 = 1.0 + alpha / a;
      a2 = 1.0 - alpha / a;
      break;
  }

  filter.band = band;
  filter.b0 = b0 / a0;
  filter.b1 = b1 / a0;
  filter.b2 = b2 / a0;
  filter.a1 = a1 / a0;
  filter.a2 = a2 / a0;
  return std::isfinite(filter.b0) && std::isfinite(filter.b1) && std::isfinite(filter.b2) &&
         std::isfinite(filter.a1) && std::isfinite(filter.a2);
}

/*!
 * \brief Give \p filter the response up to 20 kHz that it has at the rate presets are made for.
 *
 * The formulas squeeze the treble towards half the sample rate, so at 96 kHz the same band sounds
 * different than at 44.1 kHz. This looks for the coefficients with the smallest error in dB
 * (Levenberg-Marquardt). It does not change them directly, but a gain and four numbers they are
 * calculated from. Whatever values those take, the filter is stable and of minimum phase, as the
 * formulas are for the types this is used with.
 */
void CAEEqualizer::MatchDesign(unsigned int sampleRate, Filter& filter)
{
  constexpr size_t SPREAD = 32; // points from 20 Hz to 20 kHz
  constexpr size_t AROUND = 8; // points on each side of the centre, for narrow bands
  constexpr size_t AUDIBLE = SPREAD + 2 * AROUND + 1;
  constexpr size_t ABOVE = 8; // points above 20 kHz
  constexpr size_t POINTS = AUDIBLE + ABOVE;
  constexpr size_t VALUES = 5;
  constexpr double GOOD = 0.02; // dB
  constexpr double WEIGHT_ABOVE = 0.3;

  Filter design;
  if (!MakeFilter(filter.band, static_cast<unsigned int>(DESIGN_RATE), design))
    return;

  using Values = std::array<double, VALUES>;
  using Errors = std::array<double, POINTS>;
  Errors positions;
  Errors wanted;
  const Power power(design.b0, design.b1, design.b2, design.a1, design.a2);
  const double q = filter.band.octaves
                       ? 0.5 / std::sinh(std::log(2.0) / 2.0 * std::min(filter.band.width, 10.0))
                       : filter.band.width;
  for (size_t i = 0; i < AUDIBLE; ++i)
  {
    double frequency = 20.0 * std::pow(1000.0, static_cast<double>(i) / (SPREAD - 1));
    if (i >= SPREAD)
    {
      const double distance = static_cast<double>(i - SPREAD) - AROUND;
      frequency = std::clamp(filter.band.frequency * std::exp(distance / (4.0 * std::max(q, 0.5))),
                             20.0, 20000.0);
    }
    positions[i] = Power::Position(frequency, sampleRate);
    wanted[i] = 10.0 * std::log10(power.At(Power::Position(frequency, DESIGN_RATE)));
  }
  // Nobody hears what is above, but it must not be boosted more than by the formulas.
  const Power formula(filter.b0, filter.b1, filter.b2, filter.a1, filter.a2);
  for (size_t i = AUDIBLE; i < POINTS; ++i)
  {
    const double part = static_cast<double>(i - AUDIBLE + 1) / ABOVE;
    positions[i] = Power::Position(20000.0 * std::pow(sampleRate / 40000.0, part), sampleRate);
    wanted[i] = std::max(10.0 * std::log10(formula.At(positions[i])), 0.0);
  }

  const auto expand = [](const Values& values, Filter& to)
  {
    const auto pair = [](double u, double v, double& first, double& second)
    {
      second = std::tanh(v);
      first = std::tanh(u) * (1.0 + second);
    };
    to.b0 = std::pow(10.0, values[0] / 20.0);
    pair(values[1], values[2], to.b1, to.b2);
    to.b1 *= to.b0;
    to.b2 *= to.b0;
    pair(values[3], values[4], to.a1, to.a2);
  };
  const auto compare = [&](const Filter& with, Errors& errors)
  {
    const Power candidate(with.b0, with.b1, with.b2, with.a1, with.a2);
    double sum = 0.0;
    for (size_t i = 0; i < POINTS; ++i)
    {
      errors[i] = 10.0 * std::log10(candidate.At(positions[i])) - wanted[i];
      if (i >= AUDIBLE)
        errors[i] = std::max(errors[i], 0.0) * WEIGHT_ABOVE;
      sum += errors[i] * errors[i];
    }
    return sum;
  };
  const auto worst = [](const Errors& errors)
  {
    double highest = 0.0;
    for (size_t i = 0; i < AUDIBLE; ++i)
      highest = std::max(highest, std::fabs(errors[i]));
    return highest;
  };

  Errors errors;
  double sum = compare(filter, errors);
  const double before = worst(errors);
  if (!(before > GOOD))
    return;

  const auto invert = [](double first, double second, double& u, double& v)
  {
    u = std::atanh(first / (1.0 + second));
    v = std::atanh(second);
  };
  Values values;
  values[0] = 20.0 * std::log10(filter.b0);
  invert(filter.b1 / filter.b0, filter.b2 / filter.b0, values[1], values[2]);
  invert(filter.a1, filter.a2, values[3], values[4]);

  Filter best = filter;
  double damping = 0.01;
  for (int round = 0; round < 40 && worst(errors) > GOOD && damping < 1e9; ++round)
  {
    constexpr double STEP = 1e-5;
    std::array<Errors, VALUES> slopes;
    for (size_t v = 0; v < VALUES; ++v)
    {
      Values moved = values;
      moved[v] += STEP;
      Filter candidate;
      expand(moved, candidate);
      compare(candidate, slopes[v]);
      for (size_t i = 0; i < POINTS; ++i)
        slopes[v][i] = (slopes[v][i] - errors[i]) / STEP;
    }

    // The step is where (slopes' * slopes + damping) * step = -slopes' * errors.
    std::array<Values, VALUES> matrix;
    Values right;
    for (size_t r = 0; r < VALUES; ++r)
    {
      const auto product = [&](const Errors& with)
      { return std::inner_product(slopes[r].begin(), slopes[r].end(), with.begin(), 0.0); };
      for (size_t c = 0; c < VALUES; ++c)
        matrix[r][c] = product(slopes[c]);
      matrix[r][r] += damping * matrix[r][r] + 1e-12;
      right[r] = -product(errors);
    }
    Values changed = Solve(matrix, right);
    for (size_t v = 0; v < VALUES; ++v)
      changed[v] += values[v];

    Filter candidate = best;
    expand(changed, candidate);
    Errors next;
    const double nextSum = compare(candidate, next);
    if (nextSum < sum)
    {
      values = changed;
      best = candidate;
      errors = next;
      sum = nextSum;
      damping /= 4.0;
    }
    else
      damping *= 5.0;
  }

  if (worst(errors) < before)
    filter = best;
}

/*!
 * \brief The gain of a channel, squared, as a function of the frequency.
 */
class CAEEqualizer::Response
{
public:
  Response(const Channel& channel, unsigned int sampleRate)
    : m_gain(channel.gain * channel.gain), m_sampleRate(sampleRate)
  {
    for (const Filter& filter : channel.filters)
      m_powers.emplace_back(filter.b0, filter.b1, filter.b2, filter.a1, filter.a2);
  }

  double At(double frequency) const
  {
    const double position = Power::Position(frequency, m_sampleRate);
    double gain = m_gain;
    for (const Power& power : m_powers)
      gain *= power.At(position);
    return gain;
  }

private:
  double m_gain;
  unsigned int m_sampleRate;
  std::vector<Power> m_powers;
};

/*!
 * \brief Whether two channels of a chain are filtered the same way. In most presets all of them are.
 */
bool CAEEqualizer::HasSameResponse(const Channel& a, const Channel& b)
{
  return a.gain == b.gain &&
         std::equal(a.filters.begin(), a.filters.end(), b.filters.begin(), b.filters.end(),
                    [](const Filter& first, const Filter& second)
                    { return first.band == second.band; });
}

/*!
 * \brief The highest gain any channel has at any frequency from 10 Hz on. It is infinite for a
 * setup nobody can use, with a gain of thousands of dB.
 */
double CAEEqualizer::GetPeakGain(const Chain& chain, unsigned int sampleRate)
{
  const double highest = sampleRate / 2.0;
  double peak = 0.0;
  for (size_t c = 0; c < chain.channels.size(); ++c)
  {
    const Channel& channel = chain.channels[c];
    if (c > 0 && HasSameResponse(channel, chain.channels[c - 1]))
      continue;

    std::vector<double> frequencies{highest};
    for (double frequency = LOWEST_FREQUENCY; frequency < highest; frequency *= 1.04)
      frequencies.push_back(frequency);
    for (const Filter& filter : channel.filters)
    {
      if (filter.band.frequency > LOWEST_FREQUENCY)
        frequencies.push_back(filter.band.frequency);
    }
    const Response response(channel, sampleRate);

    double top = 0.0;
    double where = LOWEST_FREQUENCY;
    for (double frequency : frequencies)
    {
      const double gain = response.At(frequency);
      if (gain > top)
      {
        top = gain;
        where = frequency;
      }
    }
    // Between the points around it there can be a little more.
    for (double step = 1.02; step > 1.0002; step = std::sqrt(step))
    {
      for (double frequency : {where / step, where * step})
      {
        if (frequency < LOWEST_FREQUENCY || frequency > highest)
          continue;
        const double gain = response.At(frequency);
        if (gain > top)
        {
          top = gain;
          where = frequency;
        }
      }
    }
    peak = std::max(peak, std::sqrt(top));
  }
  return peak;
}

const CAEEqualizer::Filter* CAEEqualizer::FindFilter(const Chain& chain,
                                                     const AEEqualizerBand& band)
{
  for (const Channel& channel : chain.channels)
  {
    for (const Filter& filter : channel.filters)
    {
      if (filter.band == band)
        return &filter;
    }
  }
  return nullptr;
}

/*!
 * \param old a chain for the same sample rate: the filters both have are taken from it, because
 * \ref MatchDesign takes its time
 */
CAEEqualizer::Chain CAEEqualizer::MakeChain(std::shared_ptr<const AEEqualizerConfig> config,
                                            unsigned int sampleRate,
                                            const CAEChannelInfo& layout,
                                            const Chain& old)
{
  Chain chain;
  chain.config = std::move(config);
  chain.channels.resize(layout.Count());
  if (!chain.config)
    return chain;

  const bool hasBack = HasPlaceForBack(*chain.config, layout);
  std::vector<double> gains(layout.Count(), chain.config->preamp);
  for (const auto& preamp : chain.config->channelPreamps)
  {
    const std::vector<bool> selected = SelectChannels(preamp.channels, layout, hasBack);
    for (size_t i = 0; i < gains.size(); ++i)
      gains[i] += selected[i] ? preamp.gain : 0.0;
  }
  for (size_t i = 0; i < gains.size(); ++i)
    chain.channels[i].gain = std::pow(10.0, gains[i] / 20.0);

  for (const AEEqualizerBand& band : chain.config->bands)
  {
    Filter filter;
    if (const Filter* known = FindFilter(old, band))
    {
      filter = *known;
      filter.s1 = filter.s2 = 0.0;
    }
    else
    {
      if (!MakeFilter(band, sampleRate, filter))
        continue;
      // At 48 kHz the difference is too small to matter. The other types cannot be fitted like this:
      // they let nothing through at some frequency, or only shift the phase.
      if (sampleRate > 48000 && band.HasGain())
        MatchDesign(sampleRate, filter);
    }
    const std::vector<bool> selected = SelectChannels(band.channels, layout, hasBack);
    for (size_t i = 0; i < chain.channels.size(); ++i)
    {
      if (selected[i])
        chain.channels[i].filters.push_back(filter);
    }
  }
  return chain;
}

CAEEqualizer::Chain CAEEqualizer::MakeChainToPlay(std::shared_ptr<const AEEqualizerConfig> config,
                                                  unsigned int sampleRate,
                                                  const CAEChannelInfo& layout,
                                                  const Chain& old)
{
  Chain chain = MakeChain(std::move(config), sampleRate, layout, old);
  const double peak = chain.config ? GetPeakGain(chain, sampleRate) : 0.0;
  if (peak > 1.0)
  {
    for (Channel& channel : chain.channels)
      channel.gain /= peak;
  }
  return chain;
}

/*!
 * \brief Carry the memory of the filters over when \p to is an edit of \p from: at most one filter
 * changed, was added or was taken out. That makes the step from one to the other smaller. Between
 * two unrelated setups it would make it larger, so they start with empty filters. So does a filter
 * that jumps: what it remembers from 1 kHz would become a loud thump at 40 Hz.
 */
void CAEEqualizer::KeepMemory(const std::vector<Filter>& from, std::vector<Filter>& to)
{
  const size_t common = std::min(from.size(), to.size());
  size_t head = 0;
  while (head < common && from[head].band == to[head].band)
    ++head;
  size_t tail = 0;
  while (tail < common - head && from[from.size() - 1 - tail].band == to[to.size() - 1 - tail].band)
    ++tail;

  const size_t oldRest = from.size() - head - tail;
  const size_t newRest = to.size() - head - tail;
  if (oldRest > 1 || newRest > 1)
    return;

  const auto copy = [](const Filter& source, Filter& target)
  {
    target.s1 = source.s1;
    target.s2 = source.s2;
  };
  for (size_t i = 0; i < head; ++i)
    copy(from[i], to[i]);
  for (size_t i = 1; i <= tail; ++i)
    copy(from[from.size() - i], to[to.size() - i]);
  if (oldRest == 1 && newRest == 1 && IsClose(from[head].band, to[head].band))
    copy(from[head], to[head]);
}

void CAEEqualizer::StartFade(std::shared_ptr<const AEEqualizerConfig> config)
{
  Chain chain = MakeChainToPlay(std::move(config), m_sampleRate, m_layout, m_chain);
  for (size_t i = 0; i < chain.channels.size(); ++i)
    KeepMemory(m_chain.channels[i].filters, chain.channels[i].filters);

  m_oldChain = std::move(m_chain);
  m_chain = std::move(chain);
  m_fadeLength = std::max(1u, m_sampleRate * FADE_MS / 1000);
  m_fadePosition = 0;
  m_fading = true;
}

void CAEEqualizer::SetConfig(std::shared_ptr<const AEEqualizerConfig> config)
{
  if (m_sampleRate == 0)
    m_chain.config = std::move(config); // the filters follow with the format
  else if (m_fading)
  {
    m_next = std::move(config);
    m_hasNext = true;
  }
  else if (!IsSame(m_chain.config, config))
    StartFade(std::move(config));
}

void CAEEqualizer::SetFormat(unsigned int sampleRate, const CAEChannelInfo& layout)
{
  if (sampleRate == m_sampleRate && layout == m_layout)
    return;

  Reset();
  m_sampleRate = sampleRate;
  m_layout = layout;
  m_chain = MakeChainToPlay(m_chain.config, m_sampleRate, m_layout);
  m_limiter.SetFormat(sampleRate, layout.Count());
  m_limiter.Reset(m_chain.config != nullptr);
}

void CAEEqualizer::Reset()
{
  if (m_hasNext)
    m_chain = MakeChainToPlay(std::move(m_next), m_sampleRate, m_layout);
  m_next.reset();
  m_hasNext = false;
  m_oldChain = {};
  m_fading = false;

  for (Channel& channel : m_chain.channels)
  {
    for (Filter& filter : channel.filters)
      filter.s1 = filter.s2 = 0.0;
  }
  m_limiter.Reset(m_chain.config != nullptr);
}

void CAEEqualizer::Run(Channel& channel, const double* in, double* out, unsigned int frames)
{
  std::copy_n(in, frames, out);
  for (Filter& filter : channel.filters)
  {
    const double b0 = filter.b0;
    const double b1 = filter.b1;
    const double b2 = filter.b2;
    const double a1 = filter.a1;
    const double a2 = filter.a2;
    double s1 = filter.s1;
    double s2 = filter.s2;
    for (unsigned int i = 0; i < frames; ++i)
    {
      const double x = out[i];
      const double y = b0 * x + s1;
      s1 = b1 * x - a1 * y + s2;
      s2 = b2 * x - a2 * y;
      out[i] = y;
    }
    // Forget what has decayed far below anything audible before it becomes denormal, which is slow
    // to calculate with, and anything a broken sample left, which would never go away.
    const double level = std::fabs(s1) + std::fabs(s2);
    const bool usable = std::isfinite(level) && level > 1e-30;
    filter.s1 = usable ? s1 : 0.0;
    filter.s2 = usable ? s2 : 0.0;
  }

  // Behind the filters, so that their memory does not depend on the gain.
  if (channel.gain != 1.0)
  {
    for (unsigned int i = 0; i < frames; ++i)
      out[i] *= channel.gain;
  }
}

void CAEEqualizer::Process(float** data,
                           unsigned int planes,
                           unsigned int channels,
                           unsigned int frames)
{
  if ((!m_chain.config && !m_fading) || channels != m_chain.channels.size() || planes == 0)
    return;

  const unsigned int stride = channels / planes;
  double in[BLOCK];
  double out[BLOCK];
  double old[BLOCK];
  double weight[BLOCK];

  for (unsigned int done = 0; done < frames;)
  {
    unsigned int count = std::min(BLOCK, frames - done);
    if (m_fading)
    {
      count = std::min(count, m_fadeLength - m_fadePosition);
      for (unsigned int i = 0; i < count; ++i)
      {
        const double x = static_cast<double>(m_fadePosition + i + 1) / m_fadeLength;
        weight[i] = x * x * (3.0 - 2.0 * x);
      }
    }

    for (unsigned int c = 0; c < channels; ++c)
    {
      float* samples = planes > 1 ? data[c] + done : data[0] + done * stride + c;
      for (unsigned int i = 0; i < count; ++i)
        in[i] = samples[i * stride];

      Run(m_chain.channels[c], in, out, count);
      if (m_fading)
      {
        Run(m_oldChain.channels[c], in, old, count);
        for (unsigned int i = 0; i < count; ++i)
          out[i] = old[i] + weight[i] * (out[i] - old[i]);
      }

      for (unsigned int i = 0; i < count; ++i)
        samples[i * stride] = static_cast<float>(out[i]);
    }
    done += count;

    if (!m_fading)
      continue;
    m_fadePosition += count;
    if (m_fadePosition < m_fadeLength)
      continue;

    m_fading = false;
    m_oldChain = {};
    if (m_hasNext)
    {
      m_hasNext = false;
      SetConfig(std::move(m_next));
      m_next.reset();
    }
    if (!m_chain.config && !m_fading)
      return;
  }
}

void CAEEqualizer::Limit(float** data,
                         unsigned int planes,
                         unsigned int channels,
                         unsigned int frames)
{
  m_limiter.Process(data, planes, channels, frames, m_chain.config || m_fading);
}

std::vector<std::vector<double>> CAEEqualizer::GetResponse(const AEEqualizerConfig& config,
                                                           unsigned int sampleRate,
                                                           const CAEChannelInfo& layout,
                                                           const std::vector<double>& frequencies)
{
  const Chain chain =
      MakeChain(std::make_shared<const AEEqualizerConfig>(config), sampleRate, layout, {});
  std::vector<std::vector<double>> gains(chain.channels.size());
  for (size_t i = 0; i < gains.size(); ++i)
  {
    if (i > 0 && HasSameResponse(chain.channels[i], chain.channels[i - 1]))
    {
      gains[i] = gains[i - 1];
      continue;
    }
    const Response response(chain.channels[i], sampleRate);
    for (double frequency : frequencies)
      gains[i].push_back(10.0 * std::log10(response.At(frequency)));
  }
  return gains;
}

double CAEEqualizer::GetHeadroom(const AEEqualizerConfig& config,
                                 unsigned int sampleRate,
                                 const CAEChannelInfo& layout)
{
  const double peak = GetPeakGain(
      MakeChain(std::make_shared<const AEEqualizerConfig>(config), sampleRate, layout, {}),
      sampleRate);
  return peak > 1.0 ? 20.0 * std::log10(peak) : 0.0;
}

double CAEEqualizer::GetLoudness(const AEEqualizerConfig& config,
                                 unsigned int sampleRate,
                                 const CAEChannelInfo& layout)
{
  const Chain chain =
      MakeChainToPlay(std::make_shared<const AEEqualizerConfig>(config), sampleRate, layout);

  // The weighting of ITU-R BS.1770, which leaves out the LFE channel, at 48 kHz.
  const Power shelf(1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241,
                    0.73248077421585);
  const Power highPass(1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621);
  std::vector<Response> responses;
  for (unsigned int i = 0; i < layout.Count(); ++i)
  {
    if (layout[i] != AE_CH_LFE)
      responses.emplace_back(chain.channels[i], sampleRate);
  }
  double before = 0.0;
  double after = 0.0;
  for (double frequency = 20.0; frequency < std::min(20000.0, sampleRate / 2.0); frequency *= 1.04)
  {
    // The average of films and music falls by about 4.5 dB per octave, 1.5 dB more than what is
    // equally strong in every step of this loop.
    const double position = Power::Position(frequency, 48000);
    const double weight = shelf.At(position) * highPass.At(position) / std::sqrt(frequency);
    for (const Response& response : responses)
    {
      before += weight;
      after += weight * response.At(frequency);
    }
  }
  return before > 0.0 ? 10.0 * std::log10(after / before) : 0.0;
}

AEEqualizerChannels CAEEqualizer::GetChannelNames(const AEEqualizerConfig& config,
                                                  const CAEChannelInfo& layout)
{
  AEEqualizerChannels names;
  for (unsigned int i = 0; i < layout.Count(); ++i)
  {
    const auto known =
        std::find_if(CHANNEL_NAMES.begin(), CHANNEL_NAMES.end(),
                     [&](const ChannelName& entry) { return entry.channel == layout[i]; });
    names.push_back(known != CHANNEL_NAMES.end() ? known->name
                                                 : std::to_string(GetNumber(layout, layout[i])));
  }
  if (!HasPlaceForBack(config, layout))
  {
    std::replace(names.begin(), names.end(), std::string("RL"), std::string("SL"));
    std::replace(names.begin(), names.end(), std::string("RR"), std::string("SR"));
  }
  return names;
}
