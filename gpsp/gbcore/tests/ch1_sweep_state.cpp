// A state taken after the sweep moved channel 1's frequency must hold the new
// frequency: a load rebuilds the period from nr4's low bits and the duty unit.
//   g++ -I../gambatte/libgambatte/src -I../gambatte/libgambatte/src/sound -I../gambatte/libgambatte/include -I../gambatte/common -ffunction-sections -Wl,--gc-sections ch1_sweep_state.cpp ../gambatte/libgambatte/src/sound/{duty_unit,envelope_unit,length_counter}.cpp -o t && ./t
#include <algorithm>
#include <cstdio>
#define private public
#include "../gambatte/libgambatte/src/sound/channel1.cpp"
#undef private

int main() {
	static gambatte::SaveState state;
	gambatte::Channel1 ch;
	ch.nr4_ = 0xC1;                  // last written: frequency 0x1xx
	ch.dutyUnit_.setFreq(0x6F0, 0);  // what the sweep made of it
	ch.saveState(state);
	unsigned const got = (state.spu.ch1.nr4 & 7u) << 8 | (ch.dutyUnit_.freq() & 0xFF);
	bool const ok = got == 0x6F0 && (state.spu.ch1.nr4 & 0xF8) == 0xC0;
	std::printf("%s state holds frequency %03x (sounding 6f0)\n", ok ? "ok  " : "FAIL", got);
	return !ok;
}
