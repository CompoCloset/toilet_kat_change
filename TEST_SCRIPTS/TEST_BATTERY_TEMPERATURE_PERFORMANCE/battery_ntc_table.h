// Dual battery NTC curves for TEST_BATTERY_TEMPERATURE_PERFORMANCE only.
// Select at runtime via SET:ntc_profile=10k|20k (default 10k = original pack).
#ifndef BATTERY_NTC_TABLE_H
#define BATTERY_NTC_TABLE_H

#include <math.h>

constexpr int kBattNtcTempMinC = -40;
constexpr int kBattNtcTempMaxC = 105;
constexpr int kBattNtcTableLen = kBattNtcTempMaxC - kBattNtcTempMinC + 1;

// R25 = 10 kΩ (original production pack)
static const float kBattNtc10kCenterKohm[kBattNtcTableLen] = {
  343.6326f, 321.2809f, 300.5339f, 281.2660f, 263.3624f, 246.7177f, 231.2355f, 216.8273f, 203.4118f, 190.9144f,
  179.2666f, 168.4053f, 158.2726f, 148.8151f, 139.9837f, 131.7332f, 124.0216f, 116.8107f, 110.0648f, 103.7512f,
  97.8396f, 92.3020f, 87.1124f, 82.2471f, 77.6837f, 73.4018f, 69.3823f, 65.6077f, 62.0616f, 58.7288f,
  55.5953f, 52.6480f, 49.8747f, 47.2643f, 44.8062f, 42.4906f, 40.3086f, 38.2516f, 36.3117f, 34.4817f,
  32.7547f, 31.1243f, 29.5847f, 28.1301f, 26.7556f, 25.4562f, 24.2274f, 23.0650f, 21.9650f, 20.9239f,
  19.9380f, 19.0041f, 18.1193f, 17.2807f, 16.4857f, 15.7317f, 15.0164f, 14.3376f, 13.6933f, 13.0816f,
  12.5005f, 11.9485f, 11.4239f, 10.9252f, 10.4510f, 10.0000f, 9.5709f, 9.1626f, 8.7738f, 8.4037f,
  8.0512f, 7.7154f, 7.3953f, 7.0903f, 6.7995f, 6.5221f, 6.2576f, 6.0051f, 5.7642f, 5.5342f,
  5.3146f, 5.1049f, 4.9045f, 4.7130f, 4.5300f, 4.3551f, 4.1878f, 4.0278f, 3.8748f, 3.7283f,
  3.5882f, 3.4540f, 3.3255f, 3.2025f, 3.0846f, 2.9717f, 2.8635f, 2.7597f, 2.6603f, 2.5649f,
  2.4734f, 2.3856f, 2.3014f, 2.2206f, 2.1431f, 2.0686f, 1.9970f, 1.9283f, 1.8623f, 1.7989f,
  1.7380f, 1.6794f, 1.6231f, 1.5689f, 1.5168f, 1.4667f, 1.4185f, 1.3722f, 1.3275f, 1.2845f,
  1.2431f, 1.2033f, 1.1649f, 1.1279f, 1.0923f, 1.0580f, 1.0249f, 0.9930f, 0.9623f, 0.9326f,
  0.9040f, 0.8764f, 0.8498f, 0.8241f, 0.7994f, 0.7754f, 0.7523f, 0.7300f, 0.7085f, 0.6877f,
  0.6676f, 0.6482f, 0.6295f, 0.6113f, 0.5938f, 0.5769f
};

// R25 = 20 kΩ (candidate pack, vendor Rnor -40..45 °C)
static const float kBattNtc20kCenterKohm[kBattNtcTableLen] = {
  688.1987f, 643.7599f, 602.4863f, 564.1317f, 528.4718f, 495.2999f, 464.4269f, 435.6793f, 408.8972f, 383.9342f,
  360.6556f, 338.9373f, 318.6652f, 299.7341f, 282.0473f, 265.5154f, 250.0560f, 235.5931f, 222.0566f, 209.3816f,
  197.5082f, 186.3809f, 175.9485f, 166.1635f, 156.9819f, 148.3632f, 140.2694f, 132.6656f, 125.5193f, 118.8004f,
  112.4809f, 106.5348f, 100.9380f, 95.6678f, 90.7035f, 86.0256f, 81.6159f, 77.4577f, 73.5351f, 69.8336f,
  66.3394f, 63.0399f, 59.9231f, 56.9779f, 54.1939f, 51.5615f, 49.0715f, 46.7156f, 44.4858f, 42.3747f,
  40.3753f, 38.4811f, 36.6861f, 34.9845f, 33.3710f, 31.8406f, 30.3886f, 29.0105f, 27.7022f, 26.4599f,
  25.2798f, 24.1585f, 23.0929f, 22.0798f, 21.1164f, 20.2000f, 19.3450f, 18.5306f, 17.7547f, 17.0152f,
  16.3103f, 15.6381f, 14.9971f, 14.3856f, 13.8020f, 13.2451f, 12.7134f, 12.2057f, 11.7208f, 11.2575f,
  10.8148f, 10.3917f, 9.9872f, 9.6005f, 9.2306f, 8.8767f, 8.3645f, 8.0473f, 7.7440f, 7.4539f,
  7.1764f, 6.9108f, 6.6566f, 6.4132f, 6.1801f, 5.9569f, 5.7430f, 5.5380f, 5.3414f, 5.1530f,
  4.9723f, 4.7990f, 4.6327f, 4.4731f, 4.3199f, 4.1727f, 4.0315f, 3.8958f, 3.7654f, 3.6401f,
  3.5197f, 3.4039f, 3.2926f, 3.1855f, 3.0825f, 2.9834f, 2.8880f, 2.7962f, 2.7078f, 2.6226f,
  2.5406f, 2.4617f, 2.3855f, 2.3122f, 2.2415f, 2.1733f, 2.1076f, 2.0442f, 1.9831f, 1.9241f,
  1.8672f, 1.8122f, 1.7592f, 1.7080f, 1.6585f, 1.6107f, 1.5646f, 1.5200f, 1.4769f, 1.4353f,
  1.3950f, 1.3561f, 1.3185f, 1.2821f, 1.2469f, 1.2128f
};

inline float batteryTempCAtTableIndex(const float* table, int coldIndex, float resistanceKohm) {
  float rHi = table[coldIndex];
  float rLo = table[coldIndex + 1];
  float logHi = logf(rHi);
  float logLo = logf(rLo);
  float denom = logHi - logLo;
  float frac = (denom == 0.0f) ? 0.0f : (logHi - logf(resistanceKohm)) / denom;
  return (float)(kBattNtcTempMinC + coldIndex) + frac;
}

inline bool batteryTempCFromKohmTable(const float* table, float resistanceKohm, float* tempC) {
  if (tempC == nullptr || !(resistanceKohm > 0.0f)) {
    return false;
  }

  if (resistanceKohm >= table[0]) {
    float temp = batteryTempCAtTableIndex(table, 0, resistanceKohm);
    *tempC = temp;
    return temp >= -45.0f;
  }
  if (resistanceKohm <= table[kBattNtcTableLen - 1]) {
    float temp = batteryTempCAtTableIndex(table, kBattNtcTableLen - 2, resistanceKohm);
    *tempC = temp;
    return temp <= 110.0f;
  }
  for (int i = 0; i < kBattNtcTableLen - 1; i++) {
    if (resistanceKohm <= table[i] && resistanceKohm >= table[i + 1]) {
      *tempC = batteryTempCAtTableIndex(table, i, resistanceKohm);
      return true;
    }
  }
  return false;
}

inline bool batteryTempCFromKohmProfile(bool use20kProfile, float resistanceKohm, float* tempC) {
  const float* table = use20kProfile ? kBattNtc20kCenterKohm : kBattNtc10kCenterKohm;
  return batteryTempCFromKohmTable(table, resistanceKohm, tempC);
}

#endif
