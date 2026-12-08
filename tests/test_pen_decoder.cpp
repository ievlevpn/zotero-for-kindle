#include <doctest/doctest.h>

#include <array>
#include <initializer_list>
#include <vector>

#include "platform/pen_decoder.h"

using namespace zk;

namespace {

PenMapping identity() {
    PenMapping m;
    m.minX = 0;
    m.maxX = 1859;
    m.minY = 0;
    m.maxY = 2479;
    m.maxPressure = 4095;
    m.panelW = 1860;
    m.panelH = 2480;
    return m;
}

std::vector<PenEvent> report(PenDecoder& d, std::initializer_list<std::array<int, 3>> evs, int64_t t = 0) {
    std::vector<PenEvent> out;
    for (const auto& e : evs) {
        auto r = d.feed(e[0], e[1], e[2], t);
        out.insert(out.end(), r.begin(), r.end());
    }
    auto r = d.feed(ev::SYN, ev::SYN_REPORT, 0, t);
    out.insert(out.end(), r.begin(), r.end());
    return out;
}

}  // namespace

TEST_CASE("pen: hover, touch, move, lift, leave") {
    PenDecoder d(identity());
    auto e = report(d, {{ev::KEY, ev::BTN_TOOL_PEN, 1}, {ev::ABS, ev::ABS_X, 100}, {ev::ABS, ev::ABS_Y, 200}});
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Near);
    e = report(d, {{ev::KEY, ev::BTN_TOUCH, 1}, {ev::ABS, ev::ABS_PRESSURE, 900}});
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Down);
    CHECK(e[0].pos == Point{100, 200});
    CHECK(e[0].pressure == 900);
    CHECK_FALSE(e[0].eraser);
    e = report(d, {{ev::ABS, ev::ABS_X, 110}});
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Move);
    CHECK(e[0].pos == Point{110, 200});
    e = report(d, {{ev::KEY, ev::BTN_TOUCH, 0}});
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Up);
    e = report(d, {{ev::KEY, ev::BTN_TOOL_PEN, 0}});
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Leave);
}

TEST_CASE("pen: the eraser end is reported as such") {
    PenDecoder d(identity());
    auto e = report(d, {{ev::KEY, ev::BTN_TOOL_RUBBER, 1}, {ev::KEY, ev::BTN_TOUCH, 1}});
    REQUIRE(e.size() == 2);
    CHECK(e[0].type == PenEvent::Type::Near);
    CHECK(e[1].type == PenEvent::Type::Down);
    CHECK(e[1].eraser);
}

TEST_CASE("pen mapping: digitizer range, swapped axes, quarter turn, window origin") {
    PenMapping m = identity();
    m.maxX = 20966;  // a raw digitizer, long axis along X
    m.maxY = 15725;
    m.guessSwap();
    CHECK(m.swapXY);
    CHECK(m.map(0, 15725) == Point{1859, 0});  // raw Y becomes the panel's x
    m.swapXY = false;
    m.maxX = 1859;
    m.maxY = 2479;
    m.quarterTurns = 1;  // landscape: the panel turned clockwise
    CHECK(m.map(0, 0) == Point{2479, 0});
    m.quarterTurns = 0;
    m.origin = {0, 60};  // the window starts below the status bar
    CHECK(m.map(10, 100) == Point{10, 40});
}

TEST_CASE("pen: the side button is reported with the stroke") {
    PenDecoder d(identity());
    report(d, {{ev::KEY, ev::BTN_TOOL_PEN, 1}});
    auto e = report(d, {{ev::KEY, ev::BTN_STYLUS, 1}, {ev::KEY, ev::BTN_TOUCH, 1}});
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Down);
    CHECK(e[0].button);
}

TEST_CASE("pen: BTN_TOUCH without a pen tool is not a pen") {
    PenDecoder d(identity());
    auto e = report(d, {{ev::KEY, ev::BTN_TOUCH, 1}, {ev::ABS, ev::ABS_X, 50}});
    CHECK(e.empty());
}

TEST_CASE("pen: after SYN_DROPPED events wait for a resync with the device's state") {
    PenDecoder d(identity());
    report(d, {{ev::KEY, ev::BTN_TOOL_PEN, 1}, {ev::KEY, ev::BTN_TOUCH, 1}});  // Near + Down
    CHECK(d.feed(ev::SYN, ev::SYN_DROPPED, 0, 0).empty());
    CHECK(report(d, {{ev::KEY, ev::BTN_TOUCH, 0}, {ev::KEY, ev::BTN_TOOL_PEN, 0}}).empty());  // incomplete: ignored
    REQUIRE(d.needsResync());
    auto e = d.resync(false, false, false, false, 10, 20, 0);  // the device: pen gone
    REQUIRE(e.size() == 2);
    CHECK(e[0].type == PenEvent::Type::Up);
    CHECK(e[1].type == PenEvent::Type::Leave);
    CHECK_FALSE(d.needsResync());
}

TEST_CASE("pen: repeat hover Near is throttled to 500 ms while Down/Move/Up/Leave stay unthrottled") {
    PenDecoder d(identity());
    // First Near always emits immediately.
    auto e = report(d, {{ev::KEY, ev::BTN_TOOL_PEN, 1}, {ev::ABS, ev::ABS_X, 100}, {ev::ABS, ev::ABS_Y, 200}}, 1000);
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Near);
    // Rapid hover movement within 500 ms is suppressed.
    CHECK(report(d, {{ev::ABS, ev::ABS_X, 105}}, 1008).empty());
    CHECK(report(d, {{ev::ABS, ev::ABS_X, 110}}, 1250).empty());
    CHECK(report(d, {{ev::ABS, ev::ABS_X, 115}}, 1499).empty());
    // At >= 500 ms, hover Near emits to keep palm rejection alive.
    e = report(d, {{ev::ABS, ev::ABS_X, 120}}, 1500);
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Near);
    CHECK(e[0].pos == Point{120, 200});
    // Touching Down, Move, Up, and Leave are never throttled even 1 ms later.
    e = report(d, {{ev::KEY, ev::BTN_TOUCH, 1}}, 1501);
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Down);
    e = report(d, {{ev::ABS, ev::ABS_X, 125}}, 1502);
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Move);
    e = report(d, {{ev::KEY, ev::BTN_TOUCH, 0}}, 1503);
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Up);
    e = report(d, {{ev::KEY, ev::BTN_TOOL_PEN, 0}}, 1504);
    REQUIRE(e.size() == 1);
    CHECK(e[0].type == PenEvent::Type::Leave);
}
