/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEEqualizerFile.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <locale>
#include <optional>
#include <sstream>
#include <utility>

/*
 * The rules follow Equalizer APO's own reader (FilterEngine.cpp, BiQuadFilterFactory.cpp,
 * BiQuadFilter.cpp and ChannelFilterFactory.cpp, Copyright (C) Jonas Thedering,
 * GPL-2.0-or-later).
 */

namespace
{
using Type = AEEqualizerBand::Type;

constexpr double MIN_FREQUENCY = 0.1;
constexpr double MAX_FREQUENCY = 1000000.0;
constexpr double MAX_GAIN = 120.0;
constexpr double MIN_Q = 0.01;
constexpr double MAX_Q = 1000.0;
constexpr double MIN_OCTAVES = 0.001;
constexpr double MAX_OCTAVES = 20.0;

bool IsSpace(char c)
{
  return c == ' ' || (c >= '\t' && c <= '\r');
}

bool IsDigit(char c)
{
  return c >= '0' && c <= '9';
}

char ToUpper(char c)
{
  return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

std::string ToUpper(std::string text)
{
  for (char& c : text)
    c = ToUpper(c);
  return text;
}

std::string Trim(const std::string& text)
{
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && IsSpace(text[begin]))
    ++begin;
  while (end > begin && IsSpace(text[end - 1]))
    --end;
  return text.substr(begin, end - begin);
}

std::vector<std::string> Split(const std::string& text)
{
  std::vector<std::string> words;
  std::string word;
  for (char c : text + ' ')
  {
    if (!IsSpace(c))
      word += c;
    else if (!word.empty())
      words.push_back(std::exchange(word, {}));
  }
  return words;
}

std::string Join(const std::vector<std::string>& words)
{
  std::string text;
  for (const std::string& word : words)
    text += (text.empty() ? "" : " ") + word;
  return text;
}

size_t SkipSpaces(const std::string& text, size_t pos)
{
  while (pos < text.size() && IsSpace(text[pos]))
    ++pos;
  return pos;
}

bool Matches(const std::string& text, size_t pos, const char* word)
{
  for (; *word; ++word, ++pos)
  {
    if (pos >= text.size() || ToUpper(text[pos]) != ToUpper(*word))
      return false;
  }
  return true;
}

/*!
 * \brief Bring the numbers of a line into one form: no thousands separators a locale may put
 * between digits (no-break spaces and apostrophes), and a period for a decimal comma.
 */
std::string NormalizeNumbers(const std::string& text)
{
  static constexpr std::array<const char*, 4> SEPARATORS = {"\xC2\xA0", "\xE2\x80\xAF",
                                                            "\xE2\x80\x99", "'"};
  std::string out;
  for (size_t pos = 0; pos < text.size();)
  {
    size_t length = 0;
    for (const char* separator : SEPARATORS)
    {
      const std::string candidate(separator);
      if (text.compare(pos, candidate.size(), candidate) == 0)
        length = candidate.size();
    }
    // A no-break space in an ANSI file, as opposed to the tail of a UTF-8 character.
    if (text[pos] == '\xA0' && (pos == 0 || static_cast<unsigned char>(text[pos - 1]) < 0x80))
      length = 1;

    if (length == 0)
    {
      out += text[pos] == ',' ? '.' : text[pos];
      ++pos;
      continue;
    }
    pos += length;
    const bool grouping =
        !out.empty() && IsDigit(out.back()) && pos < text.size() && IsDigit(text[pos]);
    if (!grouping)
      out += ' ';
  }
  return out;
}

std::optional<double> ToNumber(const std::string& text)
{
  std::istringstream stream(text);
  stream.imbue(std::locale::classic());
  double value = 0.0;
  if (!(stream >> value) || stream.peek() != std::istringstream::traits_type::eof() ||
      !std::isfinite(value))
    return {};
  return value;
}

/*!
 * \brief The number at \p pos, if \p unit follows it.
 */
std::optional<std::string> ReadNumber(const std::string& text, size_t pos, const char* unit)
{
  pos = SkipSpaces(text, pos);
  const size_t begin = pos;
  while (pos < text.size() && (IsDigit(text[pos]) || text[pos] == '-' || text[pos] == '+' ||
                               text[pos] == '.' || ToUpper(text[pos]) == 'E'))
    ++pos;
  if (pos == begin || !Matches(text, SkipSpaces(text, pos), unit))
    return {};
  return text.substr(begin, pos - begin);
}

/*!
 * \brief The number that follows the word \p key and is followed by \p unit, anywhere in the line.
 */
std::optional<std::string> FindNumber(const std::string& text, const char* key, const char* unit)
{
  const std::string word(key);
  for (size_t pos = 1; pos + word.size() <= text.size(); ++pos)
  {
    if (!IsSpace(text[pos - 1]) || !Matches(text, pos, key))
      continue;
    if (auto number = ReadNumber(text, pos + word.size(), unit))
      return number;
  }
  return {};
}

std::optional<double> ToFrequency(std::string text)
{
  // With both separators in use, all but the last are thousands separators.
  while (std::count(text.begin(), text.end(), '.') > 1)
    text.erase(text.find('.'), 1);

  std::optional<double> value = ToNumber(text);
  // Exactly three decimals are a thousands separator, because that is how Room EQ Wizard writes
  // a frequency of four digits or more in many locales.
  if (value && text.size() >= 5 && text[text.size() - 4] == '.' &&
      text.find_first_of("eE") == std::string::npos)
    *value *= 1000.0;
  return value;
}

struct TypeName
{
  const char* name; //!< in capitals and without spaces
  Type type;
  bool isCorner{false}; //!< with a Q or a slope, the frequency is the corner of a shelf
};

/*!
 * \brief The names of Equalizer APO and those of Room EQ Wizard, which has changed some: "LPQ" is
 * "LP Q" since version 5.40, "NO" is "Notch" and "AP" is "All pass".
 *
 * LSC and HSC give the centre of a shelf's slope. So do "LS Q" and "HS Q", which only Room EQ
 * Wizard has: its Generic equalizer uses the formulas of the "Cookbook".
 */
const TypeName* FindType(const std::string& name)
{
  static constexpr std::array<TypeName, 21> TYPES = {{
      {"PK", Type::PEAKING},
      {"PEQ", Type::PEAKING},
      {"MODAL", Type::PEAKING},
      {"LP", Type::LOW_PASS},
      {"LPQ", Type::LOW_PASS},
      {"LP1", Type::FIRST_ORDER_LOW_PASS},
      {"HP", Type::HIGH_PASS},
      {"HPQ", Type::HIGH_PASS},
      {"HP1", Type::FIRST_ORDER_HIGH_PASS},
      {"BP", Type::BAND_PASS},
      {"LS", Type::LOW_SHELF, true},
      {"LSC", Type::LOW_SHELF},
      {"LSQ", Type::LOW_SHELF},
      {"HS", Type::HIGH_SHELF, true},
      {"HSC", Type::HIGH_SHELF},
      {"HSQ", Type::HIGH_SHELF},
      {"NO", Type::NOTCH},
      {"NOTCH", Type::NOTCH},
      {"NOTCHQ", Type::NOTCH},
      {"AP", Type::ALL_PASS},
      {"ALLPASS", Type::ALL_PASS},
  }};
  const auto it = std::find_if(TYPES.begin(), TYPES.end(),
                               [&name](const TypeName& type) { return name == type.name; });
  return it != TYPES.end() ? &*it : nullptr;
}

const char* ToName(Type type)
{
  switch (type)
  {
    case Type::LOW_SHELF:
      return "LSC";
    case Type::HIGH_SHELF:
      return "HSC";
    case Type::LOW_PASS:
      return "LPQ";
    case Type::HIGH_PASS:
      return "HPQ";
    case Type::FIRST_ORDER_LOW_PASS:
      return "LP1";
    case Type::FIRST_ORDER_HIGH_PASS:
      return "HP1";
    case Type::BAND_PASS:
      return "BP";
    case Type::NOTCH:
      return "NO";
    case Type::ALL_PASS:
      return "AP";
    case Type::PEAKING:
    default:
      return "PK";
  }
}

/*!
 * \brief Turn a shelf's slope (1 is the steepest without a bump) into Q, and a corner frequency
 * into the centre of the slope.
 */
void ResolveShelf(AEEqualizerBand& band, bool isSlope, bool isCorner)
{
  const double a = std::pow(10.0, band.gain / 40.0);
  const double sum = a + 1.0 / a;

  if (isCorner)
  {
    const double slope =
        isSlope ? band.width : 1.0 / ((1.0 / (band.width * band.width) - 2.0) / sum + 1.0);
    const double factor = std::pow(10.0, std::fabs(band.gain) / 80.0 / slope);
    if (band.type == Type::LOW_SHELF)
      band.frequency *= factor;
    else
      band.frequency /= factor;
  }
  if (isSlope)
    band.width = 1.0 / std::sqrt(sum * (1.0 / band.width - 1.0) + 2.0);
}

bool IsValid(const AEEqualizerBand& band)
{
  // Written so that a NaN fails as well.
  return band.frequency >= MIN_FREQUENCY && band.frequency <= MAX_FREQUENCY &&
         std::fabs(band.gain) <= MAX_GAIN &&
         (band.octaves ? band.width >= MIN_OCTAVES && band.width <= MAX_OCTAVES
                       : band.width >= MIN_Q && band.width <= MAX_Q);
}

/*!
 * \brief Where the parameters of a filter begin. All words before them belong to its type, so that
 * one that is not known, like a steeper or a combined filter, is never taken for a simpler one.
 */
size_t FindParameters(const std::string& text)
{
  size_t pos = 1;
  for (; pos < text.size(); ++pos)
  {
    if (IsSpace(text[pos - 1]) &&
        (Matches(text, pos, "Fc") || Matches(text, pos, "Gain") || Matches(text, pos, "BW Oct") ||
         (Matches(text, pos, "Q") && ReadNumber(text, pos + 1, ""))))
      break;
  }
  return pos;
}

/*!
 * \brief Read a filter's type and parameters, the part of its line behind ON or OFF.
 */
std::optional<AEEqualizerBand> ParseBand(const std::string& text)
{
  const size_t begin = FindParameters(text);
  const std::string parameters = text.substr(begin - 1); // with a space in front
  std::string name;
  for (const std::string& word : Split(ToUpper(text.substr(0, begin))))
    name += word;

  // "LS 6dB" or "LSC 10.8 dB": dB per octave.
  std::optional<double> slope;
  if (name.size() > 2 && name.compare(name.size() - 2, 2, "DB") == 0)
  {
    name.resize(name.size() - 2);
    const size_t number = std::min(name.find_first_of("+-.0123456789"), name.size());
    slope = ToNumber(name.substr(number));
    if (!slope)
      return {};
    name.resize(number);
  }

  const TypeName* type = FindType(name);
  if (!type)
    return {};

  AEEqualizerBand band;
  band.type = type->type;
  // Room EQ Wizard's shelves of more than 12 dB per octave are several filters in one.
  if (slope && (!band.IsShelf() || (type->isCorner && *slope > 12.0)))
    return {};

  // "H z" is how Room EQ Wizard writes the unit for some equalizers.
  auto number = FindNumber(parameters, "Fc", "Hz");
  if (!number)
    number = FindNumber(parameters, "Fc", "H z");
  const std::optional<double> frequency = number ? ToFrequency(*number) : std::nullopt;
  if (!frequency)
    return {};
  band.frequency = *frequency;

  if (band.HasGain())
  {
    number = FindNumber(parameters, "Gain", "dB");
    const std::optional<double> gain = number ? ToNumber(*number) : std::nullopt;
    if (!gain)
      return {};
    band.gain = *gain;
  }

  std::optional<double> width;
  if ((number = FindNumber(parameters, "Q", "")))
  {
    if (!(width = ToNumber(*number)))
      return {};
  }
  if (slope)
    width = *slope / 12.0;
  else if (!band.IsShelf() && (number = FindNumber(parameters, "BW Oct", "")))
  {
    if (!(width = ToNumber(*number)))
      return {};
    band.octaves = true;
  }

  if (width && *width != 0.0 && band.HasWidth())
  {
    band.width = *width;
    if (band.IsShelf())
      ResolveShelf(band, slope.has_value(), type->isCorner);
  }
  else
  {
    band.octaves = false;
    switch (band.type)
    {
      case Type::LOW_PASS:
      case Type::HIGH_PASS:
      case Type::BAND_PASS:
        band.width = std::sqrt(0.5);
        break;
      case Type::NOTCH:
        band.width = 30.0;
        break;
      case Type::LOW_SHELF:
      case Type::HIGH_SHELF:
        band.width = 0.9;
        ResolveShelf(band, true, false);
        break;
      case Type::FIRST_ORDER_LOW_PASS:
      case Type::FIRST_ORDER_HIGH_PASS:
        break;
      default:
        return {};
    }
  }

  if (!IsValid(band))
    return {};
  return band;
}

/*!
 * \brief Read the names behind "Channel:". \return false if one is unknown
 */
bool ParseChannels(const std::string& text, AEEqualizerChannels& channels)
{
  static constexpr std::array<const char*, 9> NAMES = {"L",  "R",  "C",  "LFE", "RL",
                                                       "RR", "RC", "SL", "SR"};
  channels = Split(ToUpper(text));
  if (std::find(channels.begin(), channels.end(), "ALL") != channels.end())
  {
    channels.clear();
    return true;
  }
  if (channels.empty())
    return false;
  for (std::string& name : channels)
  {
    if (name == "SUB")
      name = "LFE";
    const bool isNumber = name.size() <= 2 && std::all_of(name.begin(), name.end(), IsDigit) &&
                          name.find_first_not_of('0') != std::string::npos;
    if (!isNumber && std::find(NAMES.begin(), NAMES.end(), name) == NAMES.end())
      return false;
  }
  return true;
}

bool AddPreamp(AEEqualizerConfig& config, const AEEqualizerChannels& channels, double gain)
{
  double* total = &config.preamp;
  if (!channels.empty())
  {
    auto it = std::find_if(config.channelPreamps.begin(), config.channelPreamps.end(),
                           [&channels](const auto& preamp) { return preamp.channels == channels; });
    if (it == config.channelPreamps.end())
      it = config.channelPreamps.insert(it, {0.0, channels});
    total = &it->gain;
  }
  *total += gain;
  return std::fabs(*total) <= MAX_GAIN;
}

/*!
 * \brief A key of the form "Filter" or "Filter 12". Equalizer APO takes any key that starts with
 * the word, which a sentence in a file's notes can do as well.
 */
bool IsPlainFilterKey(const std::string& key)
{
  const std::string number = Trim(key.substr(6));
  return std::all_of(number.begin(), number.end(), IsDigit);
}

bool ChangesSound(const std::string& key)
{
  static constexpr std::array<const char*, 13> COMMANDS = {
      "Include", "Device", "If",          "ElseIf",    "Else",  "EndIf",
      "Eval",    "Copy",   "Convolution", "VSTPlugin", "Delay", "LoudnessCorrection",
      "Stage"};
  return std::find(COMMANDS.begin(), COMMANDS.end(), key) != COMMANDS.end();
}

std::string Printable(const std::string& text)
{
  std::string out = Trim(text).substr(0, 100);
  for (char& c : out)
  {
    if (c < ' ' || c > '~')
      c = '?';
  }
  return out;
}

/*!
 * \brief Write \p value without needless digits, and never with exactly three decimals: those
 * would be read back as a thousands separator.
 */
std::string ToText(double value, int decimals)
{
  std::ostringstream stream;
  stream.imbue(std::locale::classic());
  stream << std::fixed;
  stream.precision(decimals);
  stream << value;
  std::string text = stream.str();

  const size_t point = text.find('.');
  size_t end = text.find_last_not_of('0');
  if (end == point)
    --end;
  if (end == point + 3)
    ++end;
  text.resize(end + 1);
  return text == "-0" ? "0" : text;
}

} // unnamed namespace

CAEEqualizerFile::Result CAEEqualizerFile::Parse(const std::string& content)
{
  Result result;
  if (content.find('\0') != std::string::npos)
  {
    result.error = Error::NOT_TEXT;
    return result;
  }

  std::istringstream stream(content.compare(0, 3, "\xEF\xBB\xBF") == 0 ? content.substr(3)
                                                                       : content);
  AEEqualizerChannels channels;
  bool found = false;
  std::string line;
  unsigned int number = 0;

  const auto refuse = [&](Error error)
  {
    result.error = error;
    result.line = number;
    result.text = Printable(line);
    result.config = {};
    return result;
  };

  while (std::getline(stream, line))
  {
    ++number;
    const size_t colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    const std::string key = Trim(line.substr(0, colon));
    const std::vector<std::string> words = Split(NormalizeNumbers(line.substr(colon + 1)));
    const std::string value = Join(words);

    if (key == "GraphicEQ")
      return refuse(Error::GRAPHIC_EQ);
    if (ChangesSound(key))
      return refuse(Error::UNSUPPORTED_LINE);

    if (key == "Channel")
    {
      if (!ParseChannels(value, channels))
        return refuse(Error::UNSUPPORTED_LINE);
    }
    else if (key == "Preamp")
    {
      const auto text = ReadNumber(value, 0, "");
      const std::optional<double> gain = text ? ToNumber(*text) : std::nullopt;
      if (!gain || !AddPreamp(result.config, channels, *gain))
        return refuse(Error::UNSUPPORTED_LINE);
      found = true;
    }
    else if (key.compare(0, 6, "Filter") == 0)
    {
      if (words.empty())
        continue;
      const bool plain = IsPlainFilterKey(key);
      const std::string state = plain ? ToUpper(words[0]) : words[0];
      const bool enabled = state == "ON";
      if (!enabled && state != "OFF")
      {
        if (plain)
          return refuse(Error::UNSUPPORTED_LINE);
        continue;
      }
      // An unused slot of a Room EQ Wizard equalizer.
      if (words.size() < 2 || ToUpper(words[1]) == "NONE")
        continue;

      std::optional<AEEqualizerBand> band = ParseBand(value.substr(state.size()));
      if (!band)
      {
        if (enabled)
          return refuse(Error::UNSUPPORTED_LINE);
        continue;
      }
      if (result.config.bands.size() == MAX_BANDS)
        return refuse(Error::TOO_MANY_FILTERS);
      band->enabled = enabled;
      band->channels = channels;
      result.config.bands.push_back(std::move(*band));
      found = true;
    }
  }

  if (!found)
    result.error = Error::NO_FILTERS;
  return result;
}

std::string CAEEqualizerFile::Write(const AEEqualizerConfig& config)
{
  std::string text = "Preamp: " + ToText(config.preamp, 4) + " dB\n";
  AEEqualizerChannels channels;
  const auto select = [&](const AEEqualizerChannels& wanted)
  {
    if (wanted != channels)
      text += "Channel: " + (wanted.empty() ? "ALL" : Join(wanted)) + "\n";
    channels = wanted;
  };

  for (const auto& preamp : config.channelPreamps)
  {
    select(preamp.channels);
    text += "Preamp: " + ToText(preamp.gain, 4) + " dB\n";
  }

  unsigned int number = 0;
  for (const AEEqualizerBand& band : config.bands)
  {
    select(band.channels);
    text += "Filter " + std::to_string(++number) + (band.enabled ? ": ON " : ": OFF ") +
            ToName(band.type) + " Fc " + ToText(band.frequency, 4) + " Hz";
    if (band.HasGain())
      text += " Gain " + ToText(band.gain, 4) + " dB";
    if (band.HasWidth())
      text += (band.octaves ? " BW Oct " : " Q ") + ToText(band.width, 6);
    text += "\n";
  }
  return text;
}
