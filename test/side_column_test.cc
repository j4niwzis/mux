// SPDX-License-Identifier: AGPL-3.0-only
import std;
import splice;
import skia;
import skiff.scene;
import skiff.model;
import skiff.bind;
import mux.core;
import mux.config;
import mux.ui;
import gtest;

#include "gtest/gtest-macros.h"

namespace {
namespace scene = skiff::scene;
namespace model = skiff::model;
namespace ui = mux::ui;
struct shown_root {
  model::Tracked<ui::list_shown> list;
  model::Tracked<ui::side_shown> side;
  model::Tracked<ui::listing_shown> listing;
  model::Tracked<ui::elsewhere_shown> elsewhere;
  model::Tracked<ui::screen_shown> screen;
  model::Tracked<ui::connection_shown> connection;
};
using shown_model = model::Model<shown_root, skiff::bind::NoReactions>;
const auto viewport = skia::SkRect::MakeXYWH(0.0f, 0.0f, 1000.0f, 600.0f);
shown_root facts(int count) {
  shown_root root;
  auto listing = std::make_shared<ui::chat_listing>();
  for (int i = 0; i < count; ++i) {
    mux::conversation one;
    one.id.id = std::to_string(i);
    one.timeline.push_back(mux::message{});
    if (i % 2) one.row_topic = "Topic";
    ui::conversation_view view;
    view.name = "Chat " + std::to_string(i);
    listing->chats.push_back({one.id, std::move(view), {}, {}, ui::conversation_height(one)});
    listing->made_rows.emplace(one.id, std::move(one));
  }
  root.listing.fValue.listing = std::move(listing);
  root.listing.fValue.revision = 1;
  return root;
}
// The rows the list has made, as the scene says them -- "Chat N", in view --
// by N: the column's own parts are erased outside a release build, and not
// reached.
std::map<int, scene::Semantics> rows_of(auto& tree) {
  std::map<int, scene::Semantics> out;
  for (const auto& one : tree.semanticsTree())
    if (one.fLabel.starts_with("Chat ") && !one.fBounds.isEmpty() && one.fBounds.fBottom > 0.0f &&
        one.fBounds.fTop < viewport.height())
      out.emplace(std::stoi(one.fLabel.substr(5)), one);
  return out;
}
// Where each row is: its top, by N.
std::map<int, float> tops_of(auto& tree) {
  std::map<int, float> out;
  for (const auto& [n, one] : rows_of(tree))
    out.emplace(n, one.fBounds.fTop);
  return out;
}

// The side column as the window runs it, frame after frame: both models
// refreshed, what was pressed and answered delivered, ticked, laid out,
// finished.
struct side_frames {
  ui::palette colours{};
  ui::ui_shared shared{};
  ui::ui_needs needs{.colours = &colours, .shared = &shared};
  shown_model shown;
  mux::chats_model chats{mux::chats_root{}};
  skiff::bind::Binding<shown_model> shown_binding;
  skiff::bind::Binding<mux::chats_model> chats_binding;
  decltype(scene::Scene(ui::side_column(std::declval<const ui::ui_needs&>()))) tree{ui::side_column(needs)};
  double now = 0.0;
  explicit side_frames(int count) : shown(facts(count)) {}
  scene::FrameResult frame() {
    now += 16.0;
    auto& work = scene::hostWork();
    for (const auto& answer : std::exchange(work.answers, {}))
      skiff::bind::answer(tree.root(), shown, answer);
    shown_binding.refresh(tree.root(), shown);
    chats_binding.refresh(tree.root(), chats);
    tree.update(now);
    tree.layoutIfNeeded(viewport);
    return tree.finishFrame();
  }
  // The list wheeled down some notches, over its middle, and left to settle.
  void wheeled(int notches) {
    tree.dispatchPointer(scene::pointer::move{150.0f, 300.0f});
    for (int i = 0; i < notches; ++i) {
      tree.dispatchPointer(scene::pointer::scroll{150.0f, 300.0f, 0.0f, -1.0f});
      (void)frame();
    }
    for (int i = 0; i < 60; ++i)
      (void)frame();
  }
};
}

TEST(SideColumn, BoundModelsReachVirtualRowsThroughTheLocalAndKeepFullScrollExtent) {
  side_frames side(1000);
  for (int i = 0; i < 5; ++i)
    (void)side.frame();
  // A thousand chats, rows made for those in view alone: reached by the
  // bound models through the column's own, and virtual.
  const auto first = rows_of(side.tree);
  ASSERT_FALSE(first.empty());
  EXPECT_LT(first.size(), 100u);
  EXPECT_EQ(first.begin()->first, 0);
  EXPECT_FLOAT_EQ(side.tree.root().bounds().width(), 300.0f);
  // Wheeled down, the rows further down are made in place of the first:
  // the list's extent is all of them, not what it made.
  side.wheeled(100);
  const auto later = rows_of(side.tree);
  ASSERT_FALSE(later.empty());
  EXPECT_GT(later.begin()->first, first.rbegin()->first);
  EXPECT_LT(later.size(), 100u);
}

TEST(SideColumn, RightPressOpensALocalMenuAndOutsidePressClosesIt) {
  side_frames side(1);
  for (int i = 0; i < 5; ++i)
    (void)side.frame();
  const auto rows = rows_of(side.tree);
  ASSERT_EQ(rows.size(), 1u);
  const auto box = rows.begin()->second.fBounds;
  const auto before = side.tree.semanticsTree().size();
  auto& work = scene::hostWork();
  work.answers.clear();
  work.pressed.clear();
  side.tree.dispatchPointer(scene::pointer::down{box.centerX(), box.centerY(), 3});
  side.tree.dispatchPointer(scene::pointer::up{box.centerX(), box.centerY(), 3});
  // The right press answered by the column's own model: its menu, open.
  ASSERT_FALSE(work.answers.empty());
  (void)side.frame();
  EXPECT_GT(side.tree.semanticsTree().size(), before);
  // A press outside it closes it.
  side.tree.dispatchPointer(scene::pointer::down{290.0f, 580.0f, 1});
  side.tree.dispatchPointer(scene::pointer::up{290.0f, 580.0f, 1});
  (void)side.frame();
  work.pressed.clear();
  EXPECT_EQ(side.tree.semanticsTree().size(), before);
}

// The rooms standing still, at their top or away from it: no frame asked
// for, nothing laid out. (Away from the top, every frame was asked for and
// laid the list out again, 7 ms each.)
TEST(SideColumn, RoomsStandingStillAskForNoFramesAtTheTopOrAwayFromIt) {
  for (const int notches : {0, 40}) {
    side_frames side(300);
    for (int i = 0; i < 5; ++i)
      (void)side.frame();
    side.wheeled(notches);
    const auto settled = tops_of(side.tree);
    const auto before = scene::walkCounts();
    int wanted = 0;
    for (int i = 0; i < 10; ++i)
      wanted += side.frame().fWantsAnotherFrame ? 1 : 0;
    EXPECT_EQ(wanted, 0) << "wheeled " << notches;
    EXPECT_EQ(scene::walkCounts().laidOut - before.laidOut, 0u) << "wheeled " << notches;
    EXPECT_EQ(tops_of(side.tree), settled) << "wheeled " << notches;
  }
}

// A room clicked away from the top of the list: its press taken, the list
// where it was.
TEST(SideColumn, ARoomAwayFromTheTopTakesItsClick) {
  for (const int notches : {0, 40}) {
    side_frames side(300);
    for (int i = 0; i < 5; ++i)
      (void)side.frame();
    // The list's top: its first room's, before it is wheeled. A room above
    // it is under the column's head, and not to be pressed.
    const auto unmoved = rows_of(side.tree);
    ASSERT_FALSE(unmoved.empty());
    const float top = unmoved.begin()->second.fBounds.fTop;
    side.wheeled(notches);
    const auto rows = rows_of(side.tree);
    const auto shown = std::ranges::find_if(rows, [&](const auto& row) { return row.second.fBounds.fTop >= top; });
    ASSERT_NE(shown, rows.end()) << "wheeled " << notches;
    const auto box = shown->second.fBounds;
    const auto tops = tops_of(side.tree);
    auto& work = scene::hostWork();
    work.answers.clear();
    work.pressed.clear();
    side.tree.dispatchPointer(scene::pointer::move{box.centerX(), box.centerY()});
    (void)side.frame();
    side.tree.dispatchPointer(scene::pointer::down{box.centerX(), box.centerY(), 1});
    (void)side.frame();
    side.tree.dispatchPointer(scene::pointer::up{box.centerX(), box.centerY(), 1});
    EXPECT_FALSE(work.pressed.empty()) << "wheeled " << notches;
    work.pressed.clear();
    (void)side.frame();
    EXPECT_EQ(tops_of(side.tree), tops) << "wheeled " << notches;
    work.answers.clear();
  }
}
