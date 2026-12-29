// The noise channel's LFSR moved many periods in one go (a silent channel) must
// land where period-by-period stepping does.
//   g++ -I../gambatte/libgambatte/src -I../gambatte/libgambatte/src/sound -I../gambatte/libgambatte/include -I../gambatte/common -ffunction-sections -Wl,--gc-sections lfsr_jump.cpp ../gambatte/libgambatte/src/sound/{envelope_unit,length_counter}.cpp -o t && ./t
#include <algorithm>
#include <cstdio>
#define private public
#include "../gambatte/libgambatte/src/sound/channel4.cpp"
#undef private

int main() {
	using gambatte::Channel4;
	long bad = 0, n = 0;
	for (unsigned width = 0; width <= 8; width += 8) {          // 15 and 7 bit
		unsigned const nr3 = width | 1;
		unsigned long const period = toPeriod(nr3);
		for (unsigned reg = 1; reg < 0x8000; reg += 7) {
			Channel4::Lfsr step;
			step.nr3_ = nr3;
			step.master_ = true;
			step.reg_ = reg;
			for (unsigned periods = 1; periods < 80; ++periods) {
				step.event();
				Channel4::Lfsr jump;
				jump.nr3_ = nr3;
				jump.master_ = true;
				jump.reg_ = reg;
				jump.backupCounter_ = 0;
				jump.updateBackupCounter((periods - 1) * period);
				// (7 bit mode: only the low 7 bits are heard)
				unsigned const mask = width ? 0x7F : 0x7FFF;
				bad += (jump.reg_ & mask) != (step.reg_ & mask);
				++n;
			}
		}
	}
	std::printf("%s %ld of %ld wrong\n", bad ? "FAIL" : "ok  ", bad, n);
	return bad != 0;
}
