// SPDX-License-Identifier: AGPL-3.0-only
// mux.ui, driven as the window's user drives it: pressed and typed into.
import std;
import splice;
import skia;
import skiff.paint;
import skiff.nodes.image;
import skiff.nodes.text;
import skiff.nodes.flow;
import skiff.scene;
import skiff.bind;
import skiff.model;
import skiff.widgets.motion;
import mux.core;
import mux.config;
import mux.kept_root;
import mux.plugins.ui;
import mux.plugins.ui.top;
import mux.ui;
import mux.protocols;
import mux.logic.room_events;
import mux.ui.proto;
import gtest;

#include "gtest/gtest-macros.h"

namespace {
namespace scene = skiff::scene;

// ---- a view as its window runs it ------------------------------------------------
//
// Outside a release build a view's parts are erased, and not reached: it is
// found out as whoever uses it does -- by what the scene says is there, by the
// words drawn, and by pressing where something is.

// What the scene says under this label, in view.
std::optional<scene::Semantics> said_in(auto& tree, std::string_view label) {
  const auto all = tree.semanticsTree();
  const auto found = std::ranges::find_if(all, [&](const scene::Semantics& one) { return one.fLabel == label && !one.fBounds.isEmpty(); });
  return found == all.end() ? std::nullopt : std::optional(*found);
}
// The switches in view, from the top.
std::vector<scene::Semantics> toggles_in(auto& tree) {
  return tree.semanticsTree() | std::views::filter([](const scene::Semantics& one) {
           return !one.fBounds.isEmpty() &&
                  spl::visit(spl::overloaded{[](scene::semantic_role::toggle) { return true; }, [](const auto&) { return false; }}, one.fRole);
         }) |
         std::ranges::to<std::vector>();
}
// Its texts, in their order, shown or not.
std::vector<skiff::nodes::Text*> texts_in(auto& tree) {
  std::vector<skiff::nodes::Text*> found;
  scene::forEachNode<skiff::nodes::Text>(tree.root(), [&](skiff::nodes::Text& one) { found.push_back(&one); });
  return found;
}

// The words drawn, in their order, shown or not: of every text, one that
// reads its words from the model too -- a type of its own, which a search by
// type outside a release build does not come to.
std::vector<std::string> words_in(auto& tree) {
  std::vector<std::string> found;
  const auto walk = [&](this const auto& self, scene::AnyNodeRef& ref) -> void {
    scene::ErasedNode node(ref);
    spl::visit(spl::overloaded{[&](const scene::look::words& one) { found.emplace_back(one.text); }, [](const auto&) {}}, node.look());
    node.forEachChild([&](scene::AnyNodeRef& child) { self(child); });
  };
  scene::AnyNodeRef root = scene::AnyNodeRef::of(tree.root());
  walk(root);
  return found;
}

// Where words are shown: their own box, or the nearest around them with any
// -- without a font loaded, a text cut short to its width has none.
std::optional<skia::SkRect> place_of(auto& tree, std::string_view words) {
  const auto walk = [&](this const auto& self, scene::AnyNodeRef& ref, skia::SkRect around) -> std::optional<skia::SkRect> {
    scene::ErasedNode node(ref);
    if (!node.fState.fVisible)
      return std::nullopt;
    if (!node.fState.fBounds.isEmpty())
      around = node.fState.fBounds;
    if (spl::visit(spl::overloaded{[&](const scene::look::words& one) { return one.text == words; }, [](const auto&) { return false; }}, node.look()))
      return around;
    std::optional<skia::SkRect> found;
    node.forEachChild([&](scene::AnyNodeRef& child) {
      if (!found)
        found = self(child, around);
    });
    return found;
  };
  scene::AnyNodeRef root = scene::AnyNodeRef::of(tree.root());
  return walk(root, skia::SkRect::MakeEmpty());
}

// A view and the model it is bound to, frame after frame; a press goes where
// the pointer would, and what it asks is delivered as the program does.
template <class View, class Model>
struct driven {
  skia::SkFont font;
  decltype(scene::Scene(std::declval<View>())) tree;
  Model& model;
  skiff::bind::Binding<Model> binding;
  skia::SkRect viewport;
  double now = 0.0;

  driven(View view, Model& bound, float width = 500.0f, float height = 1200.0f)
      : tree(std::move(view)), model(bound), viewport(skia::SkRect::MakeWH(width, height)) {
    skiff::paint::defaultFont() = &font;
    scene::hostWork().pressed.clear();
    scene::hostWork().answers.clear();
    for (int i = 0; i < 3; ++i)
      this->frame();
  }
  ~driven() { skiff::paint::defaultFont() = nullptr; }
  driven(const driven&) = delete;
  driven& operator=(const driven&) = delete;

  void frame() {
    binding.refresh(tree.root(), model);
    now += 16.0;
    tree.update(now);
    tree.layoutIfNeeded(viewport);
    (void)tree.finishFrame();
  }
  // Whether anything answered.
  template <class... Sink>
  bool press_at(const skia::SkRect& where, Sink&... sink) {
    tree.dispatchPointer(scene::pointer::down{where.centerX(), where.centerY(), 1});
    tree.dispatchPointer(scene::pointer::up{where.centerX(), where.centerY(), 1});
    const auto pressed = std::exchange(scene::hostWork().pressed, {});
    const auto answers = std::exchange(scene::hostWork().answers, {});
    for (const auto& path : pressed)
      (void)skiff::bind::press(tree.root(), model, path, &sink...);
    for (const auto& answer : answers)
      (void)skiff::bind::answer(tree.root(), model, answer, &sink...);
    this->frame();
    return !pressed.empty() || !answers.empty();
  }
  template <class... Sink>
  bool press(std::string_view label, Sink&... sink) {
    const auto found = said_in(tree, label);
    return found && this->press_at(found->fBounds, sink...);
  }
  // On the words themselves, where what holds them has no name of its own.
  template <class... Sink>
  bool press_words(std::string_view words, Sink&... sink) {
    const auto found = place_of(tree, words);
    return found && this->press_at(*found, sink...);
  }
  [[nodiscard]] bool says(std::string_view label) { return said_in(tree, label).has_value(); }
};

// The program's side, noting only what is sent.
struct stub {
  std::vector<std::string> sent;
  int rooms_joined = 0;
  int invites_declined = 0;
  int room_cards_closed = 0;
  void choose(const mux::conversation_id&) {}
  void send(const mux::conversation_id&, std::string) {}
  void back() {}
  void open_accounts() {}
  void open_new_account() {}
  void add_account_of(mux::protocol_t) {}
  void select_account(std::string) {}
  void toggle_advanced() {}
  void toggle_plain() {}
  void submit_login() {}
  void flip_enabled(std::string) {}
  void remove_account(std::string) {}
  void open_drawer() {}
  void quit() {}
  void open_settings() {}
  void close_settings() {}
  void settings_home() {}
  void settings_animations() {}
  void pop_panel() {}
  void toggle_info() {}
  void jump_to_end() {}
  void menu_copy_image() {}
  void copy_picture(std::string) {}
  void retry_unsent() {}
  void discard_unsent() {}
  void return_to_chat() {}
  void message_menu(mux::ui::menu_facts) {}
  void menu_copy_link() {}
  void menu_copy_url() {}
  void menu_fave_sticker() {}
  void decline_room_card() { ++invites_declined; }
  void menu_save() {}
  void menu_react(std::string) {}
  void react(std::string, std::string) {}
  void close_menu() {}
  void menu_edit() {}
  void menu_copy() {}
  void menu_delete() {}
  void cancel_compose() {}
  void open_url(std::string) {}
  void load_older(const mux::conversation_id&, std::string) {}
  void load_context(const mux::conversation_id&, std::string) {}
  void load_newer(const mux::conversation_id&, std::string) {}
  void switch_account(std::string) {}
  void submit_message(std::string text) { sent.push_back(std::move(text)); }
  void send_typed() {}
  void resize_sidebar(float) {}
  void not_implemented(std::string) {}
  void message_person(const mux::conversation_id&) {}
  void jump_to_message(std::string, std::optional<std::string> = std::nullopt, std::optional<std::string> = std::nullopt) {}
  void open_search() {}
  void close_search() {}
  void search_typed(std::string) {}
  void search_step(bool) {}
  void edit_last() {}
  void reply_step(bool) {}
  void reply_to(std::string, std::string) {}
  std::vector<std::string> pictures_opened;
  void open_picture(std::string source, std::string, std::string, std::string) { pictures_opened.push_back(std::move(source)); }
  void save_picture(std::string) {}
  void close_picture() {}
  void open_file(std::string, std::string) {}
  void attach_files() {}
  void typing(bool) {}
  void settings_files() {}
  void close_send_box() {}
  void send_files() {}
  void open_member_info(std::string) {}
  void close_notice() {}
  void close_person_info() {}
  void close_room_card() { ++room_cards_closed; }
  void search_rooms(std::string, std::string) {}
  void more_rooms(std::string, std::string, std::string) {}
  void search_pick(std::size_t) {}
  void manage_space(std::string) {}
  void flip_forum(std::string) {}
  void close_forum() {}
  void manage_forum() {}
  void explore_space(std::string, std::string = {}) {}
  void join_directory_room(std::string, std::string) {}
  void create_room(std::string, std::string, bool, std::string, bool = true, bool = false,
                   std::optional<mux::conversation_id> = std::nullopt, bool = false, bool = false) {}
  void open_new_room_in(mux::conversation_id, std::string, bool) {}
  void open_leave_space(mux::conversation_id) {}
  void leave_space(mux::conversation_id, std::vector<std::string>) {}
  void close_leave_space() {}
  void find_people(std::string) {}
  void search_elsewhere(std::string) {}
  void toggle_panel() {}
  void set_bubbles(mux::choice_level_t, std::optional<mux::config::bubble_look>,
                   mux::config::look_part_t = mux::config::look_part::bubbles{}) {}
  void set_frost_blur(int) {}
  void place_spaces(std::string, mux::config::space_bar_t, std::vector<mux::config::space_item_t>,
                    std::optional<mux::config::space_bar_t>, std::optional<mux::config::space_item_t>) {}
  void set_space_bars(std::string, mux::config::space_item_t, bool, bool) {}
  void set_home_hides(mux::choice_level_t, std::optional<bool>) {}
  void set_home_direct(mux::choice_level_t, std::optional<bool>) {}
  void set_wallpaper(mux::choice_level_t, mux::config::wallpaper_pick_t) {}
  void open_aside(std::string) {}
  void close_aside() {}
  void send_in_thread(std::string, std::string, std::optional<std::string>) {}
  void attach_aside() {}
  void toggle_thread_emoji() {}
  void set_account_colour(mux::config::accent_t) {}
  void flip_account_strip() {}
  void open_replacement() {}
  void knock_room_card() {}
  void place_chat(mux::conversation_id, mux::account_id, bool) {}
  void unplace_chat(mux::conversation_id, mux::account_id) {}
  void flip_chat_strip(mux::conversation_id, mux::account_id) {}
  void set_chat_strip_colour(mux::conversation_id, mux::account_id, mux::config::accent_t) {}
  void flip_home_hide(std::string) {}
  void menu_thread() {}
  void open_new_room() {}
  void copy_text(std::string) {}
  void text_key(scene::Key, bool = false) {}
  void ask_link() {}
  void set_link(std::string, std::string) {}
  void close_link() {}
  void start_call(mux::conversation_id) {}
  void call_chosen() {}
  void dismiss_call() {}
  void menu_select() {}
  void toggle_selected(std::string) {}
  void selection_copy() {}
  void selection_delete() {}
  void selection_cancel() {}
  void accept_call() {}
  void decline_call() {}
  void hang_up() {}
  void mute_call() {}
  void settings_notifications() {}
  void set_chat_notify(mux::config::notify_mode_t) {}
  void give_passphrase(mux::proto::passphrase_for_t, std::string, std::string, std::string, std::string) {}
  void verify_person(mux::conversation_id) {}
  void verify_accept_now() {}
  void verify_cancel_now() {}
  void verify_match() {}
  void verify_mismatch() {}
  void close_verification() {}
  void flip_local_encryption() {}
  void change_passphrase() {}
  void press_loader(std::string) {}
  void stop_jump() {}
  void open_video(std::string, std::string, std::string, std::string, std::string) {}
  void join_room_card() { ++rooms_joined; }
  void toggle_emoji() {}
  void close_emoji() {}
  void insert_emoji(std::string, std::string = {}) {}
  void menu_save_gif() {}
  void show_gifs() {}
  void send_gif(std::string) {}
  void send_sticker(mux::emote) {}
  void play_audio(std::string) {}
  void menu_reactions() {}
  void close_reactions() {}
  void open_avatar(std::string) {}
  void open_manage() {}
  void close_dialog() {}
  void open_new_chat() {}
  void start_direct(std::string) {}
  void start_group(std::string) {}
  void flip_room_events() {}
  void flip_account_room_events() {}
  void flip_chat_room_events() {}
  void close_manage() {}
  void room_act(mux::room_action_t) {}
  void resize_info(float) {}
  void choose_new_proxy(int) {}
  void toggle_mute() {}
  void close_account_pages() {}
  void accounts_back() {}
  void account_page(mux::ui::account_page_t) {}
  // A protocol's own request, as its UI asks it.
  template <class Request>
  void ask_for(Request) {}
  void flip_account_receipts() {}
  void flip_account_mentions_shared() {}
  void flip_account_mentions_sealed() {}
  void accept_identity(mux::conversation_id) {}
  void proxy_kind(mux::config::proxy_kind_t) {}
  void settings_appearance() {}
  void settings_rendering() {}
  void settings_storage() {}
  void clear_stored() {}
  void show_account(std::string) {}
  void leave_chat() {}
  void close_chat() {}
  void toggle_mute_of(mux::conversation_id) {}
};

// What each test's window reads and paints with: kept until it is gone.
struct ui_state {
  mux::ui::palette colours;
  mux::ui::emoji_kept emoji;
  mux::ui::looks_shown looks;
  mux::ui::ui_shared shared;
  mux::ui::mux_paint paint;
  mux::ui::shown_model showing{mux::ui::shown_root{}};

  template <class Node, class Part> void show(Node &node, Part now) {
    mux::ui::show(showing, std::move(now));
    skiff::bind::refresh(node, showing);
  }

  ui_state() {
    paint.looks = &looks;
    paint.colours = &colours;
  }

  mux::ui::ui_needs needs(stub&) {
    return {.colours = &colours, .emoji = &emoji, .looks = &looks, .paint = &paint, .shared = &shared};
  }
};

// Android is built with static walks. A tap must also survive routing
// without a carried model: the application delivers queued presses later.
TEST(Drawer, MenuTapQueuesAnOpenRequestInPortraitAndLandscape) {
  struct sink {
    int opened = 0;
    void take(const mux::ui::request::open_drawer&) { ++opened; }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  for (const float width : {390.0f, 1000.0f}) {
    auto button = mux::ui::menu_button(colours);
    scene::Scene window(std::move(button));
    window.layoutIfNeeded(skia::SkRect::MakeWH(width, 720.0f));
    const auto menu = said_in(window, "Menu");
    ASSERT_TRUE(menu.has_value());
    const auto bounds = menu->fBounds;
    EXPECT_FLOAT_EQ(bounds.width(), 36.0f);
    EXPECT_FLOAT_EQ(bounds.height(), 36.0f);
    scene::hostWork().pressed.clear();
    scene::hostWork().answers.clear();
    scene::InputRouter router;
    const std::array layers{scene::InputRouter::Layer{window.handle(), false}};
    router.setLayers(layers);
    // The Android long-press handler delivers a short tap as down then up.
    router.pointer(scene::PointerEvent{scene::pointer::down{bounds.centerX(), bounds.centerY()}});
    router.pointer(scene::PointerEvent{scene::pointer::up{bounds.centerX(), bounds.centerY()}});
    const auto presses = std::exchange(scene::hostWork().pressed, {});
    ASSERT_EQ(presses.size(), 1u);
    EXPECT_TRUE(scene::hostWork().answers.empty());
    for (const auto& path : presses)
      ASSERT_TRUE(skiff::bind::press(window.root(), model, path, &requests));
  }
  EXPECT_EQ(requests.opened, 2);
}

TEST(MessageLinks, RepeatedMessageCardsStayBetweenTheirSurroundingText) {
  const mux::conversation chat{};
  const std::string url = "https://matrix.to/#/!room:example.org/$message";
  const std::string original = "Before " + url + " between " + url + " after";
  const auto shown = mux::ui::with_mentions(original, mux::ui::link_spans_in(original), chat, nullptr);
  ASSERT_EQ(shown.cards.size(), 2u);
  const auto pieces = mux::ui::pieces_of(shown.text, shown.links, shown.styles, shown.cards);
  ASSERT_EQ(pieces.size(), 5u);
  EXPECT_EQ(pieces[0].text, "Before ");
  ASSERT_TRUE(pieces[1].card);
  EXPECT_EQ(pieces[1].card->url, url);
  EXPECT_EQ(pieces[2].text, " between ");
  ASSERT_TRUE(pieces[3].card);
  EXPECT_EQ(pieces[3].card->url, url);
  EXPECT_EQ(pieces[4].text, " after");
}

TEST(MessageLinks, CardsKeepTheirOrderWithMentionsFormattingAndCode) {
  const mux::conversation chat{};
  const std::string first = "https://matrix.to/#/!room:example.org/$first";
  const std::string second = "https://matrix.to/#/!room:example.org/$second";
  auto html = mux::ui::read_html("<a href=\"https://matrix.to/#/@alice:example.org\">Alice</a> before "
      "<a href=\"" + first + "\">first</a> <strong>between</strong><pre>code</pre>"
      "<a href=\"" + second + "\">second</a> after");
  const auto shown = mux::ui::with_mentions(std::move(html.text), std::move(html.spans), chat, nullptr, std::move(html.styles));
  ASSERT_EQ(shown.cards.size(), 2u);
  const auto pieces = mux::ui::pieces_of(shown.text, shown.links, shown.styles, shown.cards);
  ASSERT_EQ(pieces.size(), 7u);
  EXPECT_TRUE(pieces[0].text.ends_with(" before "));
  ASSERT_TRUE(pieces[1].card);
  EXPECT_EQ(pieces[1].card->url, first);
  EXPECT_TRUE(pieces[2].text.contains("between"));
  EXPECT_FALSE(pieces[2].styles.empty());
  EXPECT_TRUE(pieces[3].code);
  EXPECT_EQ(pieces[3].text, "code");
  ASSERT_TRUE(pieces[5].card);
  EXPECT_EQ(pieces[5].card->url, second);
  EXPECT_TRUE(pieces[6].text.ends_with("after"));
}

TEST(Timeline, SelectedQuoteKeepsAllLinesAndWraps) {
  mux::ui::mentioned shown;
  shown.text = "First quoted line\nSecond quoted line\n\nAnswer";
  shown.styles.push_back({.first = 0, .last = 36, .quote = true});
  const auto quote = mux::ui::take_opening_quote(shown);
  ASSERT_TRUE(quote);
  EXPECT_EQ(*quote, "First quoted line\nSecond quoted line");
  EXPECT_EQ(shown.text, "Answer");
  mux::ui::palette colours;
  auto row = mux::ui::quote_row(colours, colours.accent, "Alice", *quote, std::nullopt, true);
  skia::SkFont font;
  skiff::paint::defaultFont() = &font;
  scene::Scene view(std::move(row));
  view.layoutIfNeeded(skia::SkRect::MakeWH(200.0f, 400.0f));
  const auto texts = texts_in(view);
  const auto text = std::ranges::find_if(texts, [&](const skiff::nodes::Text* one) { return one->text() == *quote; });
  ASSERT_NE(text, texts.end());
  EXPECT_GT((*text)->bounds().height(), 26.0f);
  skiff::paint::defaultFont() = nullptr;
}

TEST(Images, AnimatedEmotesTakePriorityOverTheirStillThumbnail) {
  auto still = skia::Raster(skia::SkImageInfo::MakeN32Premul(8, 8));
  auto moving = skia::Raster(skia::SkImageInfo::MakeN32Premul(16, 16));
  ASSERT_TRUE(still);
  ASSERT_TRUE(moving);
  for (const auto kind : {mux::emote_kind::emoji, mux::emote_kind::sticker}) {
    auto& images = mux::ui::emote_images(kind);
    auto& frames = mux::ui::emote_animations(kind);
    images.put("animation-test", still->makeImageSnapshot());
    frames.put("animation-test", {{moving->makeImageSnapshot(), 100}, {moving->makeImageSnapshot(), 100}});
    const mux::ui::from_emotes source{"animation-test", kind};
    EXPECT_TRUE(source.animated());
    ASSERT_NE(source(), nullptr);
    EXPECT_EQ((*source())->width(), 16);
    skiff::nodes::Image<mux::ui::from_emotes> image(source);
    image.keepBox();
    image.update(0.0);
    EXPECT_TRUE(image.wantsTick());
    EXPECT_TRUE(std::isfinite(image.wakeAt()));
    if (kind == mux::emote_kind::emoji) {
      skiff::nodes::BasicText<mux::ui::message_pictures> text(" ", 14.0f, skia::SkColor{0});
      text.setLinks({{.first = 0, .last = 1, .target = "animation-test", .picture = true}}, skia::SkColor{0});
      text.update(0.0);
      EXPECT_TRUE(text.wantsTick());
      EXPECT_TRUE(std::isfinite(text.wakeAt()));
      frames.clear();
      EXPECT_FALSE(std::isfinite(text.wakeAt()));
      EXPECT_FALSE(text.wantsTick());
    }
    frames.clear();
    images.clear();
  }
}

TEST(Controls, SpaceSwitchReadsEachClickWithoutReplacingTheWidget) {
  using choices = mux::config::chat_choices;
  using model_t = skiff::model::Model<choices, skiff::bind::NoReactions>;
  model_t model(choices{});
  mux::ui::palette colours;
  driven window(mux::ui::space_choice_row<&choices::muted>(colours, "Muted"), model);
  const auto made = toggles_in(window.tree);
  ASSERT_EQ(made.size(), 1u);
  for (const bool expected : {true, false, true}) {
    ASSERT_TRUE(window.press_at(made.front().fBounds));
    EXPECT_EQ(model.root().muted, expected);
    const auto now = toggles_in(window.tree);
    ASSERT_EQ(now.size(), 1u);
    EXPECT_EQ(now.front().fId, made.front().fId);
  }
}

TEST(Images, EmojiAndStickerStoresAreIndependent) {
  auto& emoji = mux::ui::emoji_images();
  auto& stickers = mux::ui::sticker_images();
  emoji.clear();
  stickers.clear();
  auto first = skia::Raster(skia::SkImageInfo::MakeN32Premul(8, 8));
  auto second = skia::Raster(skia::SkImageInfo::MakeN32Premul(16, 16));
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  emoji.put("same-source", first->makeImageSnapshot());
  stickers.put("same-source", second->makeImageSnapshot());
  EXPECT_EQ((*mux::ui::from_emotes{"same-source", mux::emote_kind::emoji}())->width(), 8);
  EXPECT_EQ((*mux::ui::from_emotes{"same-source", mux::emote_kind::sticker}())->width(), 16);
  emoji.clear();
  EXPECT_FALSE(emoji.has("same-source"));
  EXPECT_TRUE(stickers.has("same-source"));
  stickers.clear();
}

TEST(Media, APictureSaysWhatAPressOnItDoes) {
  ui_state ui;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  driven picture(mux::ui::picture_view(ui.colours, "local:ui-test-picture", 320, 240, mux::ui::picture_look{}, mux::ui::media_open{}), model);
  EXPECT_TRUE(picture.says("Open picture"));
  driven video(mux::ui::picture_view(ui.colours, "local:ui-test-video", 320, 240, mux::ui::picture_look{.video_ms = 5000}, mux::ui::media_open{}),
               model);
  EXPECT_TRUE(video.says("Play video"));
}

}  // namespace

TEST(Calls, PlacementFollowsTheModel) {
  namespace calls = mux::plugins::calls;
  calls::call_shown shown{calls::call_view{}};
  shown.now->phase = calls::call_phase::ringing_in{};
  shown.now->in_view = true;
  EXPECT_TRUE(calls::call_card_of{}(shown).has_value());
  EXPECT_FALSE(calls::call_panel_of{}(shown).has_value());
  shown.now->phase = calls::call_phase::connected{61};
  EXPECT_FALSE(calls::call_card_of{}(shown).has_value());
  EXPECT_TRUE(calls::call_panel_of{}(shown).has_value());
  shown.now->whole = true;
  EXPECT_FALSE(calls::call_card_of{}(shown).has_value());
  EXPECT_FALSE(calls::call_panel_of{}(shown).has_value());
  EXPECT_TRUE(calls::call_screen_of{}(shown).has_value());
  shown.now.reset();
  EXPECT_FALSE(calls::call_screen_of{}(shown).has_value());
}

TEST(Calls, TheCardSaysHowLongTheCallHasGoneOn) {
  namespace calls = mux::plugins::calls;
  stub program;
  ui_state ui;
  mux::ui::shown_model model(mux::ui::shown_root{});
  calls::call_shown started{calls::call_view{}};
  started.now->phase = calls::call_phase::connected{61};
  started.now->encrypted = true;
  mux::ui::show(model, started);
  driven window(calls::call_layer(ui.needs(program), calls::call_card_of{}, calls::call_ui::card{}, {.fill = true}), model);
  const auto says = [&](std::string_view time) {
    return std::ranges::any_of(words_in(window.tree), [&](const std::string& one) { return one.contains(time); });
  };
  EXPECT_TRUE(says("1:01"));
  auto next = *model.look<calls::call_shown>();
  next.now->phase = calls::call_phase::connected{62};
  mux::ui::show(model, std::move(next));
  window.frame();
  EXPECT_TRUE(says("1:02"));
  EXPECT_FALSE(says("1:01"));
}

TEST(Appearance, AThemeCardPressedPicksItsTheme) {
  struct root { skiff::model::Tracked<mux::config::look_settings> looks; };
  using model_t = skiff::model::Model<root, skiff::bind::NoReactions>;
  using field = skiff::model::Field<&mux::config::look_settings::theme>;
  model_t kept(root{});
  const mux::ui::palette colours;
  const mux::config::theme_t chosen = mux::config::theme::night{};
  ASSERT_NE(*kept.look<field>(), chosen);
  driven card(mux::ui::theme_card(colours, chosen, "Night", colours.background, colours.bubble, colours.bubble), kept);
  ASSERT_TRUE(card.press("Night"));
  EXPECT_EQ(*kept.look<field>(), chosen);
}

TEST(Proxies, DraftValidationPreservesCredentialsAndPortBounds) {
  mux::plugins::proxies::draft draft;
  EXPECT_FALSE(mux::plugins::proxies::profile_of(draft));
  draft.name = "Home";
  draft.host = "localhost";
  for (const auto& port : {"", "0", "65536", "1080junk", "-1"}) {
    draft.port = port;
    EXPECT_FALSE(mux::plugins::proxies::profile_of(draft));
  }
  draft.port = "65535";
  draft.password = "secret";
  const auto profile = mux::plugins::proxies::profile_of(draft);
  ASSERT_TRUE(profile);
  EXPECT_EQ(profile->port, 65535);
  EXPECT_EQ(profile->password, "secret");
  EXPECT_FALSE(profile->username.has_value());
}

TEST(Proxies, RequestsCarryTheDraftAndProfileIndex) {
  const mux::plugins::proxies::draft draft{.index = 2, .name = "Work", .host = "localhost", .port = "1080"};
  const mux::plugins::proxies::draft_events events;
  const auto saved = events.on(mux::plugins::proxies::save_draft{}, draft).fEvent;
  ASSERT_TRUE(saved.profile);
  EXPECT_EQ(saved.index, 2);
  EXPECT_EQ(saved.profile->name, "Work");
  EXPECT_EQ(events.on(mux::plugins::proxies::delete_draft{}, draft).fEvent.index, 2);
}

TEST(Storage, ThePassphraseIsOfferedToChangeOnlyWhereLocalDataIsSealed) {
  mux::ui::shown_model model(mux::ui::shown_root{});
  mux::ui::palette colours;
  driven view(mux::plugins::storage::seal_settings_view(colours), model);
  EXPECT_TRUE(view.says("Encrypt local data"));
  EXPECT_FALSE(view.says("Change the passphrase"));
  mux::ui::show(model, mux::ui::local_seal{true});
  view.frame();
  EXPECT_TRUE(view.says("Change the passphrase"));
}

TEST(Controls, NameStatusRowsDeclareTheirSelection) {
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  driven row(mux::ui::two_lines(colours, "Alice", "online", 14.0f, 2.0f,
      mux::ui::two_line_style{.first_ink = colours.accent, .selectable = true}), model);
  const auto lines = texts_in(row.tree);
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0]->text(), "Alice");
  EXPECT_EQ(lines[1]->text(), "online");
  EXPECT_TRUE(lines[0]->selectable());
  EXPECT_TRUE(lines[1]->selectable());
}

TEST(Controls, PersonSearchRowSendsItsIdAndNamesItsAction) {
  struct sink {
    std::string started;
    void take(const mux::ui::request::start_direct& request) { started = request.user; }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  const mux::found_person person{.id = "@alice:example.com", .name = "Alice"};
  driven row(mux::ui::found_person_row(colours, person), model);
  ASSERT_TRUE(row.press("Alice", requests));
  EXPECT_EQ(requests.started, person.id);
}

TEST(Controls, TheIdPressedCopiesItsLinkOrElseItself) {
  struct sink {
    std::vector<std::string> copied;
    void take(const mux::ui::request::copy_text& request) { copied.push_back(request.text); }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  mux::ui::palette colours;
  const std::string id = "#room:example.com";
  for (const std::string link : {std::string(), std::string("https://matrix.to/#/#room:example.com")}) {
    model_t model(0);
    const auto revision = model.revision();
    driven row(mux::ui::id_line(colours, id, link), model, 240.0f);
    ASSERT_TRUE(row.press("Copy ID", requests));
    ASSERT_FALSE(requests.copied.empty());
    EXPECT_EQ(requests.copied.back(), link.empty() ? id : link);
    // What it says of it is its own: the model is not told.
    EXPECT_EQ(model.revision(), revision);
  }
  EXPECT_EQ(requests.copied.size(), 2u);
}

TEST(Proxies, LocalEditorPressesSendTypedSaveAndDeleteRequests) {
  struct sink {
    std::optional<mux::plugins::proxies::save> saved;
    int removed = -1;
    void take(const mux::plugins::proxies::save& request) { saved = request; }
    void take(const mux::plugins::proxies::remove& request) { removed = request.index; }
    void take(const mux::plugins::proxies::open_list&) {}
    void take(const mux::ui::request::close_settings&) {}
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  const mux::config::proxy_settings profile{.name = "Home", .host = "localhost", .port = 1080};
  driven editor(mux::plugins::proxies::editor_view(colours, profile, 2), model);
  ASSERT_TRUE(editor.press("Save", requests));
  ASSERT_TRUE(requests.saved.has_value());
  ASSERT_TRUE(requests.saved->profile);
  EXPECT_EQ(requests.saved->index, 2);
  EXPECT_EQ(requests.saved->profile->name, "Home");
  ASSERT_TRUE(editor.press("Delete", requests));
  EXPECT_EQ(requests.removed, 2);
}

TEST(Controls, MemberRowPressSendsItsId) {
  struct sink {
    std::string opened;
    void take(const mux::ui::request::open_member_info& request) { opened = request.id; }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  const mux::member person{.id = "@alice:example.com", .name = "Alice"};
  driven row(mux::ui::member_row(colours, person, "Online"), model);
  ASSERT_TRUE(row.press("Alice", requests));
  EXPECT_EQ(requests.opened, person.id);
}

TEST(Window, APhoneIsOneWithItsKeyboardUpAndAPanelHasRoomOrTheWindow) {
  using shape = mux::ui::window_shape;
  EXPECT_TRUE((shape{390.0f, 780.0f}.phone()));
  EXPECT_TRUE((shape{390.0f, 380.0f}.phone()));  // a keyboard over half of it
  EXPECT_FALSE((shape{560.0f, 400.0f}.phone()));
  EXPECT_FALSE((shape{390.0f, 780.0f, mux::config::layout::landscape{}}.phone()));
  EXPECT_TRUE((shape{1100.0f, 720.0f}.holds_beside(300.0f, 320.0f)));
  EXPECT_FALSE((shape{780.0f, 390.0f}.holds_beside(300.0f, 320.0f)));
  EXPECT_FALSE((shape{390.0f, 780.0f}.holds_beside(100.0f, 10.0f)));
}

TEST(Controls, ActionTileComputesOptionalRequestAtPressTime) {
  struct action {
    using Answer = std::optional<mux::ui::request::not_implemented>;
    const std::string* current;
    Answer operator()() const {
      if (current->empty()) return std::nullopt;
      return mux::ui::request::not_implemented{*current};
    }
  };
  struct sink {
    std::vector<std::string> asked;
    void take(const mux::ui::request::not_implemented& request) { asked.push_back(request.what); }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  std::string current;
  driven tile(mux::ui::action_tile(colours, "Action", mux::ui::icon::info{}, action{&current}), model);
  // As wide as its row gives it: alone, it has no width, and is nowhere.
  tile.tree.root().apply({.width = 120.0f});
  tile.frame();
  // Nothing to ask yet: a press on it asks nothing.
  ASSERT_TRUE(tile.says("Action"));
  (void)tile.press("Action", requests);
  EXPECT_TRUE(requests.asked.empty());
  current = "Updated action";
  ASSERT_TRUE(tile.press("Action", requests));
  ASSERT_EQ(requests.asked.size(), 1u);
  EXPECT_EQ(requests.asked.front(), current);
}

TEST(Forms, LinkEditorSubmitsItsModelFields) {
  struct sink {
    std::optional<mux::ui::request::set_link> saved;
    void take(const mux::ui::request::set_link& request) { saved = request; }
    void take(const mux::ui::request::close_link&) {}
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  driven box(mux::ui::link_box(colours, mux::ui::link_facts{"Original", "https://example.com"}), model);
  ASSERT_TRUE(box.press("Apply", requests));
  ASSERT_TRUE(requests.saved.has_value());
  EXPECT_EQ(requests.saved->text, "Original");
  EXPECT_EQ(requests.saved->url, "https://example.com");
}

TEST(Forms, LinkEditorActionsAreVisibleAndReceivePointerPresses) {
  struct sink {
    int applied = 0, cancelled = 0;
    void take(const mux::ui::request::set_link&) { ++applied; }
    void take(const mux::ui::request::close_link&) { ++cancelled; }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  for (const float width : {240.0f, 390.0f, 1000.0f}) {
    driven box(mux::ui::link_box(colours, mux::ui::link_facts{"Text", "https://example.com"}), model, width, 400.0f);
    const auto cancel = said_in(box.tree, "Cancel"), apply = said_in(box.tree, "Apply");
    ASSERT_TRUE(cancel.has_value());
    ASSERT_TRUE(apply.has_value());
    EXPECT_LT(cancel->fBounds.fRight, apply->fBounds.fLeft);
    for (const auto& one : {*cancel, *apply}) {
      EXPECT_GE(one.fBounds.height(), 36.0f);
      EXPECT_GE(one.fBounds.fLeft, 0.0f);
      EXPECT_LE(one.fBounds.fRight, width);
      ASSERT_TRUE(box.press_at(one.fBounds, requests));
    }
  }
  EXPECT_EQ(requests.applied, 3);
  EXPECT_EQ(requests.cancelled, 3);
}

TEST(Forms, PassphraseSubmissionReadsBoundModel) {
  struct sink {
    std::optional<mux::ui::request::give_passphrase> saved;
    void take(const mux::ui::request::give_passphrase& request) { saved = request; }
  } requests;
  mux::ui::shown_model model;
  mux::ui::passphrase_facts facts{mux::config::passphrase_for::change{}, std::nullopt};
  facts.current = "old";
  facts.fresh = facts.again = "new";
  facts.file = "/tmp/keys";
  mux::ui::show(model, std::optional(facts));
  mux::ui::palette colours;
  driven box(mux::ui::passphrase_box(colours), model);
  ASSERT_TRUE(box.press("Change", requests));
  ASSERT_TRUE(requests.saved.has_value());
  EXPECT_EQ(requests.saved->current, "old");
  EXPECT_EQ(requests.saved->fresh, "new");
  EXPECT_EQ(requests.saved->again, "new");
  EXPECT_EQ(requests.saved->file, "/tmp/keys");
}
TEST(Forms, LeaveSpaceChoicesAndRoomsAreModelEdits) {
  struct sink {
    std::optional<mux::plugins::spaces::leave_space> saved;
    bool cancelled = false;
    void take(const mux::plugins::spaces::leave_space& request) { saved = request; }
    void take(const mux::ui::request::close_shown<mux::plugins::spaces::leave_space_facts>&) { cancelled = true; }
  } requests;
  skiff::model::Model<int, skiff::bind::NoReactions> model(0);
  mux::ui::palette colours;
  mux::plugins::spaces::leave_space_facts facts;
  facts.name = "Space";
  facts.rooms = {{"one", "One"}, {"two", "Two"}};
  driven box(mux::plugins::spaces::leave_space_box(colours, facts), model);
  ASSERT_TRUE(box.press("Leave space", requests));
  ASSERT_TRUE(requests.saved.has_value());
  EXPECT_TRUE(requests.saved->rooms.empty());
  ASSERT_TRUE(box.press("Leave all rooms", requests));
  ASSERT_TRUE(box.press("Leave space", requests));
  EXPECT_EQ(requests.saved->rooms, (std::vector<std::string>{"one", "two"}));
  // Some of them: each with a switch of its own.
  EXPECT_FALSE(box.says("Two"));
  ASSERT_TRUE(box.press("Leave some rooms", requests));
  ASSERT_TRUE(box.press("Two", requests));
  ASSERT_TRUE(box.press("Leave space", requests));
  EXPECT_EQ(requests.saved->rooms, (std::vector<std::string>{"two"}));
  ASSERT_TRUE(box.press("Two", requests));
  ASSERT_TRUE(box.press("Leave space", requests));
  EXPECT_TRUE(requests.saved->rooms.empty());
  ASSERT_TRUE(box.press("Cancel", requests));
  EXPECT_TRUE(requests.cancelled);
}

TEST(Emoji, EquallyNamedPacksKeepSeparateSources) {
  const std::vector<mux::emote> images{
      {.shortcode = "one", .url = "mxc://a/one", .pack = "Animals", .pack_room = "!one:a", .pack_key = "a"},
      {.shortcode = "two", .url = "mxc://a/two", .pack = "Animals", .pack_room = "!two:a", .pack_key = "a"},
      {.shortcode = "three", .url = "mxc://a/three", .pack = "Animals", .pack_room = "!one:a", .pack_key = "a"}};
  const auto groups = mux::ui::grouped_emotes(images, "Custom");
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].second.size(), 2u);
  EXPECT_EQ(groups[1].second.size(), 1u);
  const auto pack = mux::ui::source_pack(groups[0].second, groups[0].first);
  ASSERT_TRUE(pack);
  EXPECT_EQ(pack->chat, "!one:a");
  EXPECT_EQ(pack->key, "a");
  EXPECT_FALSE(mux::ui::source_pack(images, "Recent"));
}

TEST(TextMenu, FormattingAndHistoryFollowTheFieldCapabilities) {
  const auto empty = mux::ui::field_menu_items({.text = false}, false);
  EXPECT_FALSE(empty[0].enabled);
  EXPECT_FALSE(empty[1].enabled);
  EXPECT_FALSE(empty[2].enabled);
  EXPECT_FALSE(empty.back().enabled);
  const auto selected = mux::ui::field_menu_items({.selection = true, .formats = true, .undo = true}, false);
  EXPECT_TRUE(selected[0].enabled);
  EXPECT_TRUE(selected[2].enabled);
  EXPECT_EQ(selected.back().label, "Formatting ›");
  const auto formats = mux::ui::field_menu_items({.selection = true, .formats = true}, true);
  const auto quote = std::ranges::find(formats, "Quote", &mux::ui::text_menu_item::label);
  ASSERT_NE(quote, formats.end());
  EXPECT_TRUE(quote->enabled);
  EXPECT_EQ(quote->shortcut, "Ctrl+Shift+.");
  bool quote_key = false;
  spl::visit(spl::overloaded{[&](const mux::ui::request::text_key& key) {
                              quote_key = key.key == scene::keys::kPeriod && key.shift && key.control;
                            }, [](const auto&) {}}, quote->action);
  EXPECT_TRUE(quote_key);

  const auto masked = mux::ui::field_menu_items({.selection = true, .masked = true, .formats = true}, false);
  EXPECT_FALSE(masked[2].enabled);
  EXPECT_FALSE(masked[3].enabled);
  EXPECT_EQ(masked.back().label, "Select All");
}


TEST(Selection, TelegramActionsHaveWidthAndDispatchOnDesktopAndPhone) {
  for (const float width : {390.0f, 1000.0f}) {
    stub program;
    ui_state ui;
    driven bar(mux::ui::selection_bar(ui.needs(program)), ui.showing, width, 60.0f);
    EXPECT_FALSE(bar.says("Clear message selection"));  // nothing selected: no bar
    mux::ui::show(ui.showing, mux::ui::selection_shown{2, 1u, true});
    bar.frame();
    struct sink {
      int forwarded = 0, deleted = 0, cleared = 0;
      void take(const mux::ui::request::selection_asked<mux::plugins::forward::feature>&) { ++forwarded; }
      void take(const mux::ui::request::selection_delete&) { ++deleted; }
      void take(const mux::ui::request::selection_cancel&) { ++cleared; }
    } requests;
    for (const std::string_view action : {"Forward selected messages", "Delete selected messages", "Clear message selection"}) {
      const auto shown = said_in(bar.tree, action);
      ASSERT_TRUE(shown.has_value()) << action;
      EXPECT_GE(shown->fBounds.fLeft, 0.0f) << action;
      EXPECT_LE(shown->fBounds.fRight, width) << action;
      ASSERT_TRUE(bar.press_at(shown->fBounds, requests)) << action;
    }
    EXPECT_EQ(requests.forwarded, 1);
    EXPECT_EQ(requests.deleted, 1);
    EXPECT_EQ(requests.cleared, 1);
    // One of them not to be deleted: still said, and a press on it nothing.
    mux::ui::show(ui.showing, mux::ui::selection_shown{3, 1u, false});
    bar.frame();
    (void)bar.press("Delete selected messages", requests);
    EXPECT_EQ(requests.deleted, 1);
    mux::ui::show(ui.showing, mux::ui::selection_shown{});
    bar.frame();
    EXPECT_FALSE(bar.says("Clear message selection"));
  }
}

TEST(Images, AnimationDeadlinesFollowVariableFrameDurationsAndLoop) {
  auto surface = skia::Raster(skia::SkImageInfo::MakeN32Premul(8, 8));
  ASSERT_TRUE(surface);
  mux::ui::animation_cache frames;
  frames.put("timed", {{surface->makeImageSnapshot(), 40}, {surface->makeImageSnapshot(), 100}});
  EXPECT_DOUBLE_EQ(frames.next_frame_at("timed", 0.0), 40.0);
  EXPECT_DOUBLE_EQ(frames.next_frame_at("timed", 39.5), 40.0);
  EXPECT_DOUBLE_EQ(frames.next_frame_at("timed", 40.0), 140.0);
  EXPECT_DOUBLE_EQ(frames.next_frame_at("timed", 139.0), 140.0);
  EXPECT_DOUBLE_EQ(frames.next_frame_at("timed", 140.0), 180.0);
  EXPECT_DOUBLE_EQ(frames.next_frame_at("timed", 184.0), 280.0);
  EXPECT_FALSE(std::isfinite(frames.next_frame_at("missing", 10.0)));
  frames.clear();
  EXPECT_FALSE(std::isfinite(frames.next_frame_at("timed", 10.0)));
}

TEST(Images, LateAnimationsWakeSettledImagesWithoutScrolling) {
  auto still = skia::Raster(skia::SkImageInfo::MakeN32Premul(8, 8));
  auto moving = skia::Raster(skia::SkImageInfo::MakeN32Premul(8, 8));
  ASSERT_TRUE(still);
  ASSERT_TRUE(moving);
  const std::string key = "late-animation";
  const auto check = [&](auto source, auto& images, auto& frames) {
    frames.clear();
    images.put(key, still->makeImageSnapshot());
    auto root = skiff::compose::column(skiff::compose::vbox(0.0f, {.fill = true}),
        skiff::compose::styled({.fill = true}, skiff::nodes::Image<decltype(source)>(source)));
    scene::Scene view(std::move(root));
    const auto viewport = skia::SkRect::MakeWH(8.0f, 8.0f);
    view.update(0.0);
    view.layoutIfNeeded(viewport);
    (void)view.finishFrame();
    view.update(16.0);
    view.layoutIfNeeded(viewport);
    const auto settled = view.finishFrame();
    EXPECT_TRUE(settled.fDamage.isEmpty());
    EXPECT_FALSE(std::isfinite(settled.fWakeAtMs));
    skiff::nodes::Image<decltype(source)>* held = nullptr;
    scene::forEachNode<skiff::nodes::Image<decltype(source)>>(view.root(), [&](auto& one) { held = &one; });
    ASSERT_NE(held, nullptr);
    auto& image = *held;
    EXPECT_FALSE(image.wantsTick());
    EXPECT_FALSE(scene::work::ticking().contains(image.fState.id()));

    frames.put(key, {{moving->makeImageSnapshot(), 40}, {still->makeImageSnapshot(), 100}});
    EXPECT_TRUE(scene::work::pending().contains(image.fState.id()));
    view.update(32.0);
    view.layoutIfNeeded(viewport);
    const auto animated = view.finishFrame();
    EXPECT_TRUE(scene::work::ticking().contains(image.fState.id()));
    EXPECT_TRUE(std::isfinite(animated.fWakeAtMs));
    EXPECT_FALSE(animated.fWantsAnotherFrame);

    frames.clear();
    view.update(48.0);
    view.layoutIfNeeded(viewport);
    EXPECT_FALSE(std::isfinite(view.finishFrame().fWakeAtMs));
    EXPECT_FALSE(image.wantsTick());
  };
  check(mux::ui::from_moving_thumbnail{key}, mux::ui::thumbnails(), mux::ui::animations());
  check(mux::ui::from_moving_whole{key}, mux::ui::whole_pictures(), mux::ui::animations());
  check(mux::ui::from_emotes{key}, mux::ui::emoji_images(), mux::ui::emoji_animations());
  check(mux::ui::from_moving_thumbnail{key, true}, mux::ui::sticker_images(), mux::ui::sticker_animations());
}

TEST(Images, AvatarSourceChangeInvalidatesCachedImageAndRejectsStaleDownloads) {
  auto surface = skia::Raster(skia::SkImageInfo::MakeN32Premul(8, 8));
  ASSERT_TRUE(surface);
  mux::ui::avatar_cache cache;
  EXPECT_TRUE(cache.use_source("user", "mxc://old"));
  cache.put("user", surface->makeImageSnapshot());
  EXPECT_FALSE(cache.use_source("user", "mxc://old"));
  EXPECT_TRUE(cache.has("user"));
  EXPECT_TRUE(cache.use_source("user", "mxc://new"));
  EXPECT_FALSE(cache.has("user"));
  EXPECT_FALSE(cache.accepts_source("user", "mxc://old"));
  EXPECT_TRUE(cache.accepts_source("user", "mxc://new"));
  cache.put("user", surface->makeImageSnapshot());
  EXPECT_TRUE(cache.use_source("user", std::nullopt));
  EXPECT_FALSE(cache.has("user"));
  EXPECT_FALSE(cache.accepts_source("user", "mxc://new"));
  EXPECT_FALSE(cache.use_source("user", std::nullopt));
}

TEST(Html, DisclosuresKeepSummaryBodyNestingAndInitialOpenState) {
  const auto read = mux::ui::read_html(
      "<p>Before</p><details><summary><b>More</b></summary><p>Body</p>"
      "<details open><summary>Inner</summary><pre><code>code</code></pre></details></details><p>After</p>");
  ASSERT_EQ(read.disclosures.size(), 2u);
  const auto& outer = read.disclosures[0];
  const auto& inner = read.disclosures[1];
  EXPECT_FALSE(outer.open);
  EXPECT_TRUE(inner.open);
  EXPECT_FALSE(outer.parent);
  EXPECT_EQ(inner.parent, std::optional<std::size_t>{0});
  EXPECT_EQ(read.text.substr(outer.summary_first, outer.summary_last - outer.summary_first), "More");
  EXPECT_EQ(read.text.substr(inner.summary_first, inner.summary_last - inner.summary_first), "Inner");
  EXPECT_LE(outer.first, inner.first);
  EXPECT_GE(outer.last, inner.last);
  EXPECT_TRUE(std::ranges::any_of(read.styles, [](const auto& style) { return style.block && style.code; }));
  const auto fallback = mux::ui::read_html("<details><p>Body without a summary</p></details>");
  ASSERT_EQ(fallback.disclosures.size(), 1u);
  EXPECT_EQ(fallback.disclosures[0].summary_first, fallback.disclosures[0].summary_last);
}

TEST(Html, BlockListsAndCellsKeepTheirBoundaries) {
  const auto read = mux::ui::read_html(
      "before<h4>Heading</h4><ol start=3><li>First</li><li value=9>Second<ul><li>Nested</li></ul></li></ol>"
      "<table><tr><th>A</th><th>B</th></tr><tr><td>C</td><td>D</td></tr></table><script>hidden</script>");
  EXPECT_EQ(read.text, "before\nHeading\n3. First\n9. Second\n  • Nested\nA | B\nC | D");
}

TEST(Html, CustomEmojiCopiesItsLabelAndSourceInsteadOfAnEmptyPlaceholder) {
  const auto read = mux::ui::read_html("Hi <img data-mx-emoticon src=\"mxc://example/emoji\" alt=\":party:\">!");
  ASSERT_EQ(read.spans.size(), 1u);
  EXPECT_EQ(read.spans[0].plain, ":party:");
  skiff::nodes::BasicText<mux::ui::message_pictures> text(read.text, 13.0f, skia::SkColor{0});
  text.setLinks(read.spans, skia::SkColor{0});
  const auto all = text.copiedRange(0, read.text.size());
  EXPECT_EQ(all.text, "Hi :party:!");
  ASSERT_EQ(all.atoms.size(), 1u);
  EXPECT_EQ(all.atoms[0].target, "mxc://example/emoji");
  const auto emoji = text.copiedRange(read.spans[0].first, read.spans[0].last);
  EXPECT_EQ(emoji.text, ":party:");
  ASSERT_EQ(emoji.atoms.size(), 1u);
  EXPECT_EQ(emoji.atoms[0].first, 0u);
}

TEST(Html, MixedReactionTextKeepsWordsAndResolvesEveryCustomEmoji) {
  const std::vector<mux::emote> emojis{{.shortcode = "party", .url = "mxc://example/party"}};
  const auto shown = mux::ui::emoji_text_of("a reaction :party: and :unknown: mxc://example/other", emojis);
  EXPECT_EQ(shown.text, "a reaction \u2003 and :unknown: \u2003");
  ASSERT_EQ(shown.spans.size(), 2u);
  EXPECT_EQ(shown.spans[0].target, "mxc://example/party");
  EXPECT_EQ(shown.spans[0].plain, ":party:");
  EXPECT_EQ(shown.spans[1].target, "mxc://example/other");
}

TEST(About, DependencyPagesUseUniqueResolvedIds) {
  std::set<std::string_view> ids;
  ASSERT_FALSE(mux::plugins::about::about_data::libraries.empty());
  ASSERT_FALSE(mux::plugins::about::about_data::primary_libraries.empty());
  std::set<std::string_view> primary;
  for (const auto id : mux::plugins::about::about_data::primary_libraries) {
    EXPECT_TRUE(primary.insert(id).second);
    EXPECT_NE(mux::plugins::about::library_of(id), nullptr);
    EXPECT_FALSE(id.starts_with("rust:")); // Crates belong on their library's dependency pages.
  }
  EXPECT_TRUE(primary.contains("splice"));
  for (const auto& library : mux::plugins::about::about_data::libraries) {
    EXPECT_TRUE(ids.insert(library.id).second);
    EXPECT_FALSE(library.version.empty());
    EXPECT_FALSE(library.license.empty());
    for (const auto dep : library.dependencies)
      EXPECT_NE(mux::plugins::about::library_of(dep), nullptr) << library.id << " -> " << dep;
  }
}

TEST(Reactions, MixedCustomEmojiKeepTheOriginalReactionKeyWhenClicked) {
  struct sink {
    std::string id, key;
    void take(const mux::ui::request::react& request) { id = request.id; key = request.key; }
  } requests;
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  mux::ui::looks_shown looks;
  driven chip(mux::plugins::reactions::reaction_chip(colours, looks, "$message", "a reaction :party:", 2, false,
      {{.shortcode = "party", .url = "mxc://example/party"}}), model);
  // At the view's top left, 26 high and at least as wide.
  ASSERT_TRUE(chip.press_at(skia::SkRect::MakeWH(24.0f, 24.0f), requests));
  EXPECT_EQ(requests.id, "$message");
  EXPECT_EQ(requests.key, "a reaction :party:");
}

TEST(Controls, RoomEventsDropdownAsksForTheWayPicked) {
  struct sink {
    std::vector<std::size_t> asked;
    void take(const mux::ui::request::set_events_way& request) {
      const auto& [level, way] = request;
      asked.push_back(way);
    }
  } requests;
  struct root {
    skiff::model::Tracked<mux::config::chat_choices> choices;
    skiff::model::Tracked<mux::ui::room_events_picked> picked;
  };
  skiff::model::Model<root, skiff::bind::NoReactions> model(root{});
  mux::ui::palette colours;
  driven field(mux::ui::event_kinds_field<mux::config::chat_choices>(colours, mux::choice_level::chat{}), model);
  // Closed, the way in effect alone; pressed, every one.
  // Opening it asks nothing: said by what is pressed next.
  (void)field.press_words("As above", requests);
  EXPECT_TRUE(requests.asked.empty());
  ASSERT_TRUE(field.press_words("Custom", requests));
  EXPECT_EQ(requests.asked, (std::vector<std::size_t>{mux::ui::kEventsCustom}));
}

TEST(Reactions, Msc4027ImagesAndTextRenderTogetherInPanelBodies) {
  const auto body = mux::ui::reaction_body_of("before mxc://example/one mxc://example/two mxc://example/one after", {});
  ASSERT_TRUE(body.html.has_value());
  const auto read = mux::ui::read_html(*body.html);
  ASSERT_EQ(read.spans.size(), 3u);
  EXPECT_TRUE(read.text.starts_with("before "));
  EXPECT_TRUE(read.text.ends_with(" after"));
  EXPECT_EQ(read.spans[0].target, "mxc://example/one");
  EXPECT_EQ(read.spans[1].target, "mxc://example/two");
  EXPECT_EQ(read.spans[2].target, "mxc://example/one");
}
TEST(History, ReactionsTargetEachEditAndNeverGuessMissingEditIds) {
  mux::message message{.id = "$original", .body = {"third", std::nullopt}, .edited = true};
  message.versions = {{{"first", std::nullopt}, {}, "$original"}, {{"second", std::nullopt}, {}, "$edit1"}};
  message.latest_edit_event = "$edit2";
  const auto versions = mux::plugins::edit_history::edit_versions_of(message);
  ASSERT_EQ(versions.size(), 3u);
  EXPECT_EQ(versions[0].id, "$original");
  EXPECT_EQ(versions[1].id, "$edit1");
  EXPECT_EQ(versions[2].id, "$edit2");
  message.versions[1].event.clear();
  message.latest_edit_event.clear();
  const auto legacy = mux::plugins::edit_history::edit_versions_of(message);
  EXPECT_EQ(legacy[0].id, "$original");
  EXPECT_TRUE(legacy[1].id.empty());
  EXPECT_TRUE(legacy[2].id.empty());
}

TEST(Explore, RepliesBelongToTheOpeningAccountAndSearch) {
  const mux::account_id xmpp{mux::protocol::xmpp{}, "alice@example.org"};
  const mux::account_id matrix{mux::protocol::matrix{}, "@alice:example.org"};
  mux::plugins::explore::shown facts{.by = xmpp, .server = "rooms.example.org", .query = "lounge"};
  mux::change::directory_listed reply{.by = matrix, .server = facts.server, .query = facts.query};
  EXPECT_FALSE(mux::plugins::explore::accepts_listing(facts, reply));
  reply.by = xmpp;
  EXPECT_TRUE(mux::plugins::explore::accepts_listing(facts, reply));
  reply.query = "old query";
  EXPECT_FALSE(mux::plugins::explore::accepts_listing(facts, reply));
  reply.query = facts.query;
  reply.server = "other.example.org";
  EXPECT_FALSE(mux::plugins::explore::accepts_listing(facts, reply));
  reply.server = facts.server;
  reply.space = "!space:example.org";
  EXPECT_FALSE(mux::plugins::explore::accepts_listing(facts, reply));
}

TEST(Protocols, XmppFormsAndEventControlsUseItsCapabilities) {
  const auto xmpp = mux::state_before(mux::protocol::xmpp{});
  const auto matrix = mux::state_before(mux::protocol::matrix{});
  EXPECT_EQ(mux::proto::directory_server_of(xmpp, "alice@example.org/client"), "example.org");
  EXPECT_TRUE(mux::proto::offers(xmpp, mux::proto::feature::room_directory{}));
  EXPECT_TRUE(mux::proto::offers(xmpp, mux::proto::feature::room_creation{}));
  EXPECT_FALSE(mux::proto::offers(xmpp, mux::proto::feature::sticker_packs{}));
  EXPECT_TRUE(mux::proto::room_event_kinds_of(xmpp).empty());
  EXPECT_EQ(mux::proto::room_event_kinds_of(matrix).size(), mux::all_room_events.size());
  const auto form = mux::proto::room_creation_form_of(xmpp, "example.org");
  EXPECT_TRUE(form.address_required);
  EXPECT_FALSE(form.encryption);
  EXPECT_FALSE(form.federation);
  const mux::plugins::new_room::room_form_of<mux::protocol::xmpp> facts{.own_server = "example.org", .by = mux::account_id{mux::protocol::xmpp{}, "alice@example.org"}};
  const mux::plugins::new_room::room_creation_events<mux::plugins::new_room::room_form_of<mux::protocol::xmpp>> submit{facts};
  mux::plugins::new_room::room_draft draft{.name = "Lounge", .topic = "Welcome", .address = "lounge@rooms.example.org"};
  const auto event = submit.on(mux::plugins::new_room::submit_room{}, draft).fEvent;
  ASSERT_TRUE(event.has_value());
  EXPECT_EQ(event->alias, draft.address);
  EXPECT_EQ(event->name, draft.name);
  EXPECT_FALSE(event->encrypted);
  draft.address.clear();
  EXPECT_FALSE(submit.on(mux::plugins::new_room::submit_room{}, draft).fEvent.has_value());
}

TEST(StartChat, XmppAddressesAndKnownContactsStayInItsForm) {
  mux::plugins::start_chat::start_of<mux::protocol::xmpp> facts{.people = {{"bob@example.org", "Bob"}},
      .by = mux::account_id{mux::protocol::xmpp{}, "alice@example.org"}};
  EXPECT_FALSE(mux::plugins::start_chat::direct_address(facts.by, "@bob:example.org"));
  EXPECT_TRUE(mux::plugins::start_chat::direct_address(facts.by, "new@example.org"));
  facts.query = "new@example.org";
  const auto rows = mux::plugins::start_chat::people_rows(facts);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ((*rows.begin()).first, facts.query);
  facts.query = "bob";
  const auto known = mux::plugins::start_chat::people_rows(facts);
  ASSERT_EQ(known.size(), 1u);
  EXPECT_EQ((*known.begin()).first, "bob@example.org");
}

TEST(RoomInvites, ThePickerAsksForTheOneTypedForBothProtocols) {
  const auto picks = [](auto protocol, const std::string& address, const std::string& room_id, const std::string& user) {
    using Protocol = decltype(protocol);
    const mux::account_id account{protocol, address};
    // Picked: the user, whom the part invites to the room the dialog is for.
    const mux::plugins::start_chat::invite_of<Protocol> inviting{.query = user, .by = account,
        .inviting = mux::conversation_id{account, room_id}, .room_name = "Lounge"};
    const auto event = mux::plugins::start_chat::start_chat_request(inviting);
    ASSERT_TRUE(event.has_value());
    EXPECT_EQ(event->user, user);
    const mux::plugins::start_chat::start_of<Protocol> starting{.query = user, .by = account};
    const auto direct = mux::plugins::start_chat::start_chat_request(starting);
    ASSERT_TRUE(direct.has_value());
    EXPECT_EQ(direct->user, user);
  };
  picks(mux::protocol::matrix{}, "@alice:example.org", "!room:example.org", "@bob:example.org");
  picks(mux::protocol::xmpp{}, "alice@example.org", "room@rooms.example.org", "bob@example.org");
}

TEST(Controls, ScalarSettingsIgnoreOtherModelsAndChangeOnlyTheirNamedField) {
  using choices = mux::config::chat_choices;
  using field = skiff::model::Field<&choices::room_events>;
  mux::ui::palette colours;
  // The window model contains many bools and optional bools. This control
  // belongs to the settings model, even when the window binding walks it.
  mux::ui::shown_model shown(mux::ui::shown_root{});
  skiff::bind::Binding<decltype(shown)> window_binding;
  choices initial;
  initial.room_events = false;
  initial.muted = true;
  skiff::model::Model<choices, skiff::bind::NoReactions> model(initial);
  {
    driven view(mux::ui::show_hide_field<mux::ui::link_previews_setting, std::optional<bool>, field>(colours, mux::choice_level::chat{}), model);
    window_binding.refresh(view.tree.root(), shown);
    ASSERT_TRUE(view.press(mux::ui::link_previews_setting::yes));
    EXPECT_EQ(model.root().room_events, true);
    EXPECT_EQ(model.root().muted, true);
  }
  driven limit(mux::ui::jump_search_field<std::optional<std::int64_t>, skiff::model::Field<&choices::jump_search>>(
      colours, mux::choice_level::chat{}), model);
  window_binding.refresh(limit.tree.root(), shown);
  ASSERT_TRUE(limit.press("500"));
  EXPECT_EQ(model.root().jump_search, 500);
  EXPECT_EQ(model.root().room_events, true);
}

TEST(StartChat, GoPicksTheAddressTypedAndOtherModelsLeaveItAlone) {
  struct sink {
    std::vector<std::string> picked;
    void take(const mux::plugins::start_chat::pick& one) { picked.push_back(one.user); }
  } requests;
  mux::ui::palette colours;
  using facts_t = mux::plugins::start_chat::start_of<mux::protocol::matrix>;
  facts_t facts{.query = "@bob:example.org", .by = mux::account_id{mux::protocol::matrix{}, "@alice:example.org"}};
  facts.rows = mux::plugins::start_chat::people_rows(facts);
  skiff::model::Model<facts_t, skiff::bind::NoReactions> owner(facts);
  driven view(mux::plugins::start_chat::start_chat_view(colours, facts), owner, 460.0f, 600.0f);
  mux::model other;
  skiff::bind::refresh(view.tree.root(), other.chats());
  ASSERT_TRUE(view.press(mux::plugins::start_chat::button_of(facts), requests));
  EXPECT_EQ(requests.picked, (std::vector<std::string>{"@bob:example.org"}));
}

TEST(Composer, ReplacementActionRemainsVisibleInNarrowPanes) {
  auto manager = skia::SkFontMgr_New_Custom_Directory("/usr/share/fonts");
  auto face = manager ? manager->matchFamilyStyle("DejaVu Sans", skia::SkFontStyle()) : nullptr;
  if (!face) GTEST_SKIP() << "Needs a font for wrapping";
  skiff::paint::fonts().setPrimary(face);
  skia::SkFont font(face);
  skiff::paint::defaultFont() = &font;
  struct clear_font { ~clear_font() { skiff::paint::defaultFont() = nullptr; } } clear;
  mux::ui::palette colours;
  scene::Scene view(mux::ui::replaced_room_bar(colours));
  for (float width : {240.0f, 340.0f, 720.0f}) {
    view.layoutIfNeeded(skia::SkRect::MakeWH(width, 400.0f));
    const auto button = said_in(view, "Join New Room");
    ASSERT_TRUE(button.has_value()) << width;
    EXPECT_GE(button->fBounds.fLeft, 0.0f);
    EXPECT_LE(button->fBounds.fRight, width);
    EXPECT_GT(button->fBounds.height(), 0.0f);
    const auto texts = texts_in(view);
    ASSERT_FALSE(texts.empty());
    EXPECT_GE(button->fBounds.fTop, texts.front()->bounds().fBottom);
  }
}

TEST(Controls, ChatNotificationChoicesApplyValuesAndPreserveOtherSettings) {
  mux::config::chat_choices initial;
  initial.muted = true;
  initial.notify.on = true;
  initial.notify.mentions = false;
  initial.notify.sound = true;
  initial.room_events = false;
  using model_t = skiff::model::Model<mux::config::chat_choices, skiff::bind::NoReactions>;
  model_t model(initial);
  mux::ui::palette colours;
  driven field(mux::ui::chat_on_field(colours), model);
  using words = mux::ui::notify_on_setting;
  for (const auto& [button, on] : std::array<std::pair<std::string_view, std::optional<bool>>, 4>{
           std::pair{words::yes, std::optional<bool>(true)}, {words::no, false}, {"Default", std::nullopt}, {words::yes, true}}) {
    ASSERT_TRUE(field.press(button)) << button;
    auto expected = initial;
    expected.muted = on == false;
    expected.notify.on = on == true ? on : std::nullopt;
    EXPECT_EQ(model.root(), expected) << button;
  }
}

TEST(RoomCreation, DialogRefreshesLocalChoicesWithoutAnotherModelChange) {
  mux::ui::palette colours;
  const mux::plugins::new_room::room_form_of<mux::protocol::matrix> facts{.own_server = "example.org",
      .by = mux::account_id{mux::protocol::matrix{}, "@alice:example.org"}};
  mux::ui::shown_model owner(mux::ui::shown_root{});
  driven form(mux::plugins::new_room::create_room_view(colours, facts), owner, 480.0f, 760.0f);
  const auto revision = owner.revision();
  // Encrypted, or advanced: each its switch. A room anyone may join is not
  // offered to be encrypted.
  const auto invited = toggles_in(form.tree).size();
  ASSERT_GE(invited, 2u);
  ASSERT_TRUE(form.press("Anyone"));
  EXPECT_EQ(toggles_in(form.tree).size(), invited - 1);
  ASSERT_TRUE(form.press("Invite only"));
  EXPECT_EQ(toggles_in(form.tree).size(), invited);
  // All of it the form's own: the window's model is not told.
  EXPECT_EQ(owner.revision(), revision);
  EXPECT_TRUE(form.says("Cancel"));
  EXPECT_TRUE(form.says("Create room"));
}

TEST(Search, RoomAddressSuggestionsRespectSelectedProtocol) {
  const mux::account_id xmpp{mux::protocol::xmpp{}, "alice@example.org"};
  const mux::account_id matrix{mux::protocol::matrix{}, "@alice:example.org"};
  EXPECT_EQ(mux::ui::room_address_for(xmpp, "lounge@conference.example.org"),
            std::optional<std::string>("lounge@conference.example.org"));
  EXPECT_EQ(mux::ui::room_address_for(matrix, "#lounge:example.org"),
            std::optional<std::string>("#lounge:example.org"));
  EXPECT_FALSE(mux::ui::room_address_for(matrix, "lounge@conference.example.org").has_value());
  EXPECT_FALSE(mux::ui::room_address_for(xmpp, "#lounge:example.org").has_value());
  EXPECT_FALSE(mux::ui::room_address_for(matrix, "@alice:example.org").has_value());
}

TEST(Appearance, RoomStylesUseTheirOwnAccountAndNearestSpace) {
  mux::kept_root kept;
  const mux::account_id alice{mux::protocol::matrix{}, "@alice:example.org"};
  const mux::account_id bob{mux::protocol::matrix{}, "@bob:example.org"};
  const mux::conversation_id room{alice, "!room:example.org"}, space{alice, "!space:example.org"};
  kept.looks.fValue.style = {.font = "Client font", .monospace = "Client code"};
  kept.accounts.put(alice.address, mux::config::account_t{.shared = {.style = mux::config::style_settings{.font = "Alice font"}}});
  kept.accounts.put(bob.address, mux::config::account_t{.shared = {.style = mux::config::style_settings{.font = "Bob font"}}});
  kept.chats.put(space, mux::config::chat_choices{.style = {.theme = mux::config::theme::night{}}});
  kept.chats.put(room, mux::config::chat_choices{.style = {.monospace = "Room code"}});
  std::map<mux::conversation_id, mux::conversation_id> parents{{room, space}};
  const mux::chat_settings reads{&kept, &parents};
  const auto selected = reads.style_of(bob, room);
  EXPECT_EQ(selected.font, "Alice font");
  EXPECT_EQ(selected.monospace, "Room code");
  EXPECT_EQ(selected.theme, std::optional<mux::config::theme_t>(mux::config::theme::night{}));
  EXPECT_EQ(reads.style_of(bob, std::nullopt).font, "Bob font");
  EXPECT_EQ(reads.style_of(std::nullopt, std::nullopt).font, "Client font");
}


TEST(Verification, EmojiWrapWithinPhoneWidthsWithoutChangingOrder) {
  using model_t = skiff::model::Model<int, skiff::bind::NoReactions>;
  model_t model(0);
  mux::ui::palette colours;
  const mux::verification_step_t step = mux::verification_step::compare{{0, 1, 2, 3, 4, 5, 6}};
  for (float width : {240.0f, 320.0f, 390.0f}) {
    driven row(mux::plugins::encryption::emoji_row(colours, step), model, width, 400.0f);
    // Each emoji's text, in the order they are compared in.
    std::vector<skia::SkRect> cells;
    for (const skiff::nodes::Text* one : texts_in(row.tree))
      if (cells.size() < 7 && one->text() == mux::sas_emoji[cells.size()].first)
        cells.push_back(one->bounds());
    ASSERT_EQ(cells.size(), 7u) << width;
    for (const auto& [previous, box] : std::views::zip(cells, cells | std::views::drop(1))) {
      EXPECT_GE(box.fLeft, 0.0f);
      EXPECT_LE(box.fRight, width);
      // Beside the one before it, or on a line below.
      EXPECT_TRUE(box.fTop > previous.fTop || box.fLeft >= previous.fRight) << width;
    }
    EXPECT_GT(cells.back().fTop, cells.front().fTop) << width;
  }
}

TEST(Info, MatrixProfileIdCopiesItsLink) {
  struct sink {
    std::string copied;
    void take(const mux::ui::request::copy_text& request) { copied = request.text; }
  } requests;
  ui_state ui;
  const mux::account_id alice{mux::protocol::matrix{}, "@alice:example.org"};
  const std::string bob = "@bob:example.org";
  ui.shared.protocol_states[alice] = mux::proto::matrix::state{.online = true};
  mux::ui::person_facts facts;
  facts.name = "Bob";
  driven details(mux::ui::person_card_details<mux::protocol::matrix>(ui.colours, ui.shared, alice, bob, facts), ui.showing);
  ASSERT_TRUE(details.press("Copy ID", requests));
  EXPECT_EQ(requests.copied, "https://matrix.to/#/@bob:example.org");
}


TEST(Appearance, AvatarRoundingIsProportional) {
  EXPECT_FLOAT_EQ(mux::ui::avatar_radius(40.0f, 0.0f), 0.0f);
  EXPECT_FLOAT_EQ(mux::ui::avatar_radius(40.0f, 25.0f), 5.0f);
  EXPECT_FLOAT_EQ(mux::ui::avatar_radius(96.0f, 25.0f), 12.0f);
  EXPECT_FLOAT_EQ(mux::ui::avatar_radius(40.0f, 100.0f), 20.0f);
}

TEST(Appearance, ThemeConfigurationValidatesColorsAndPreservesAlpha) {
  EXPECT_EQ(mux::ui::theme_colour_of("#123456"), 0xff123456u);
  EXPECT_EQ(mux::ui::theme_colour_of("80123456"), 0x80123456u);
  EXPECT_FALSE(mux::ui::theme_colour_of("#12"));
  EXPECT_FALSE(mux::ui::theme_colour_of("#GGGGGG"));
  EXPECT_EQ(mux::ui::theme_colour_word(0x80123456u), "#80123456");
  mux::config::custom_theme custom;
  custom.background = 0xff112233u;
  custom.corner_radius = 14.0;
  const mux::config::theme_t selected = mux::config::theme::day{};
  auto draft = mux::ui::theme_details_initial(selected, {{"day", custom}});
  EXPECT_EQ(draft.colours.background, "#112233");
  EXPECT_EQ(draft.corner, "14");
  const auto saved = mux::ui::theme_details_events{}.on(mux::ui::save_theme_details{}, draft);
  const auto& asked = std::get<1>(saved).fEvent;
  ASSERT_TRUE(asked);
  ASSERT_TRUE(asked->custom);
  EXPECT_EQ(asked->theme, selected);
  EXPECT_EQ(asked->custom->background, custom.background);
  EXPECT_EQ(asked->custom->corner_radius, custom.corner_radius);
  auto colours = mux::ui::palette_of(selected, mux::config::accent::theme_own{}, 100);
  mux::ui::apply_theme(colours, *asked->custom);
  EXPECT_EQ(colours.background, *custom.background);
  EXPECT_EQ(colours.widgets.fCorner, 14.0f);
  draft.font = "100";
  const auto invalid = mux::ui::theme_details_events{}.on(mux::ui::save_theme_details{}, draft);
  EXPECT_FALSE(std::get<1>(invalid).fEvent);
  const auto reset = mux::ui::theme_details_events{}.on(mux::ui::reset_theme_details{}, draft);
  EXPECT_FALSE(reset.fEvent.custom);
}

TEST(Plugins, TypingSaysWhoIsTypingAsTelegramDoes) {
  mux::conversation chat;
  // A chat of its own: names are kept by the chat, and another test's with
  // no id either had them kept as nobody's.
  chat.id = {mux::account_id{mux::protocol::matrix{}, "@me:x.org"}, "!typing:x.org"};
  chat.members = {{.id = "@a:x.org", .name = "Ann"}, {.id = "@b:x.org", .name = "Bob"}, {.id = "@c:x.org", .name = "Cy"},
                  {.id = "@d:x.org", .name = "Dee"}};
  const auto said = [&] {
    return extend(mux::contract::chat_status{}, mux::type_tag<mux::plugins::typing::feature>{}, std::as_const(chat));
  };
  auto& typing = std::get<mux::plugins::typing::chat_part<mux::message>>(chat.plugins).who;
  EXPECT_FALSE(said());
  typing = {"@a:x.org"};
  EXPECT_EQ(said().value_or(""), "Ann is typing…");
  typing = {"@a:x.org", "@b:x.org"};
  EXPECT_EQ(said().value_or(""), "Ann and Bob are typing…");
  typing = {"@a:x.org", "@b:x.org", "@c:x.org", "@d:x.org"};
  EXPECT_EQ(said().value_or(""), "Ann, Bob and 2 more are typing…");
}

TEST(Plugins, PreviewLineRunsWhitespaceTogetherAndCutsAtAWord) {
  EXPECT_EQ(mux::plugins::previews::preview_line("  one\n\ttwo   three "), "one two three");
  const std::string long_line = std::string(150, 'a') + " " + std::string(100, 'b');
  const std::string cut = mux::plugins::previews::preview_line(long_line);
  EXPECT_EQ(cut, std::string(150, 'a') + "…");
}

TEST(Plugins, PinnedBarShowsWhileThereIsAPin) {
  namespace pins = mux::plugins::pins;
  ui_state ui;
  mux::ui::shown_model model(mux::ui::shown_root{});
  driven bar(pins::pinned_bar(ui.colours), model);
  EXPECT_FALSE(bar.says("Pinned message"));
  mux::ui::show(model, pins::shown{pins::pin_view{"$pinned", "Pinned message", "hello"}});
  bar.frame();
  EXPECT_TRUE(bar.says("Pinned message"));
  mux::ui::show(model, pins::shown{});
  bar.frame();
  EXPECT_FALSE(bar.says("Pinned message"));
}

TEST(Plugins, SearchBarSaysWhichOfHowManyIsShown) {
  namespace search = mux::plugins::search;
  const search::found_said_t said;
  EXPECT_EQ(said(search::shown{.open = true}), "");
  EXPECT_EQ(said(search::shown{.of = 0, .asked = true, .open = true}), "No results");
  EXPECT_EQ(said(search::shown{.at = 2, .of = 12, .asked = true, .open = true}), "3 of 12");
}
