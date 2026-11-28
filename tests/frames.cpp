#include "contact_frame.hpp"

#include <cstdlib>
#include <iostream>

namespace {
void check(bool value, const char* reason) {
    if (!value) {
        std::cerr << reason << '\n';
        std::exit(1);
    }
}
}

int main() {
    cad::FrameAssembler assembler;
    const std::array slots{cad::Contact{4, .1, .2, true, true}, cad::Contact{8, .5, .6, true, true}};
    const std::array continuation{cad::Contact{12, .3, .4, false, true}};
    auto frame = assembler.accept(2, 100, slots, 1'000, true);
    check(frame && frame->count == 2 && frame->contacts[1].id == 8 && frame->shift, "Parallel frame");
    frame = assembler.accept(1, 101, slots, 1'100, false);
    check(frame && frame->count == 1, "Unused padding ignored");
    check(!assembler.accept(3, 102, slots, 1'200, true), "Partial frame withheld");
    frame = assembler.accept(0, 102, continuation, 1'201, false);
    check(frame && frame->count == 3 && frame->contacts[2].id == 12 && !frame->contacts[2].down &&
          frame->microseconds == 1'200 && frame->shift, "Hybrid frame preserves original timestamp and lift");
    frame = assembler.accept(0, 103, {}, 1'300, false);
    check(frame && frame->count == 0, "Empty frame releases contacts");
    check(!assembler.accept(3, 104, slots, 1'400, false), "New partial frame");
    frame = assembler.accept(0, 105, continuation, 1'500, false);
    check(frame && frame->count == 0, "Mismatched scan time invalidates partial data");
    check(!assembler.accept(3, 106, slots, 2'000, false), "New partial before timeout");
    frame = assembler.accept(0, 106, continuation, 53'000, false);
    check(frame && frame->count == 0, "Stale continuation invalidates partial data");
    check(!assembler.accept(3, 107, slots, 54'000, false), "New partial before duplicate");
    check(!assembler.accept(0, 107, slots, 54'001, false), "Duplicate ID rejected");
    check(!assembler.accept(33, 108, slots, 55'000, false), "Oversize contact count rejected");
}
