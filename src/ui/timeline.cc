// SPDX-License-Identifier: AGPL-3.0-only
// mux.ui:timeline -- A chat's messages.
module;
#include "../inline_in_release.h"
#include "skiff/named.h"
export module mux.ui.messages:timeline;

import std;
import splice;
import skia;
import skiff.paint;
import skiff.scene;
import skiff.compose;
import skiff.nodes.flow;
import skiff.nodes.scroll;
import skiff.nodes.text;
import skiff.widgets.loader;
import skiff.widgets.wallpaper;
import mux.core;
import mux.platform.video;
import mux.config;
import mux.logic.links;
import mux.protocols;
import mux.ui.base;
import mux.composition;
import mux.plugins.types;
import mux.plugins.ui;
import mux.ui.proto;
import :message;
import :composer;

export namespace mux::ui {

// The messages, and over them, where one has scrolled up from the newest,
// the way back down. Each is placed by its own spec.
// What a message's menu is made from: the message, and what it carries.

// A chat's background shown on a wallpaper: the theme's gradient and
// Telegram's pattern, a plain colour (what is behind showing), or a picture.
void show_wallpaper_on(wallpaper_t& wall, const config::wallpaper_t& chosen, const palette& colours, const looks_shown& looks) {
  // Frosted's blur, as chosen: 0 to 100 for none to about five pixels.
  wall.setBlur(static_cast<float>(looks.window.frost) / 100.0f);
  // And each look's and element's own, where it frosts: made once for a size.
  std::vector<float> blurs;
  for (const config::bubble_look* look : {&looks.bubbles, &looks.panels, &looks.bubbles_everywhere, &looks.panels_everywhere})
    if (frosts(*look)) {
      blurs.push_back(blur_of(*look, looks.window));
      for (const auto& [name, member] : config::kElementBlurNames)
        blurs.push_back(element_blur_of(*look, member, looks.window));
    }
  wall.setBlurs(std::move(blurs));
  spl::visit(spl::overloaded{[&](config::wallpaper::theme) {
                                     wall.setFreeform({});
                                     wall.setPicture(nullptr);
                                     wall.setGradient(scene::Gradient{colours.chat_top, colours.chat});
                                     wall.setPattern(telegram_pattern(), colours.pattern);
                                   },
                                   // As tdesktop's default background without its
                                   // pattern: its four colours, in Telegram's
                                   // freeform gradient (Data::DefaultWallPaper).
                                   [&](config::wallpaper::plain) {
                                     wall.setPicture(nullptr);
                                     wall.setGradient(std::nullopt);
                                     wall.setPattern(nullptr, 0);
                                     wall.setFreeform({skia::colorSetARGB(255, 219, 221, 187), skia::colorSetARGB(255, 107, 165, 135),
                                                       skia::colorSetARGB(255, 213, 216, 141), skia::colorSetARGB(255, 136, 184, 132)});
                                   },
                                   [&](const config::wallpaper::picture& at) {
                                     wall.setFreeform({});
                                     wall.setGradient(std::nullopt);
                                     wall.setPattern(nullptr, 0);
                                     wall.setPicture(wallpaper_picture(at.path));
                                   }},
                chosen);
}

// ---- the timeline as a window of its list ------------------------------------------
// What the timeline is told by the program (the shown model): which chat --
// or which thread of it, by its root -- how it shows it (its room events,
// readers, link previews, its first unread), and what to aim at.
struct timeline_told {
  std::optional<conversation_id> of;
  std::optional<std::string> aside;
  skiff::compose::WindowAim<std::string> aim;
  room_event_filter filter;
  // What the plugins' flags say of the chat (contract::chat_flags).
  chat_flags_t flags{};
  // What its rows are made with: the program's, handed down.
  const bubble_needs* needs = nullptr;
  std::optional<std::string> unread_from;
  double frost = 10.0;
  // The chat's looks, by their number: the rows made again as they change.
  std::uint64_t looks = 0;
  // What the program has fetched -- link previews, rooms found to be there:
  // the window read again as more come, and the rows whose came made again.
  std::size_t fetched = 0;
  friend bool operator==(const timeline_told&, const timeline_told&) = default;
};
// What the chat's list is told, and the thread's: the program's, in the
// shown model, each its own part.
struct chat_told : timeline_told {};
struct aside_told : timeline_told {};
// What the corner over the chat's list shows besides the way down: a way
// back to where a jump in this chat came from, one to the chat a jump
// left, and the loader while a jump is on its way.
// The way down over the chat's list: whether it is wanted, as the list
// says, and the chat's unread, as tdesktop's (the program keeps it).
struct way_down_shown {
  bool wanted = false;
  std::size_t unseen = 0;
  friend bool operator==(const way_down_shown&, const way_down_shown&) = default;
};
struct chat_ways {
  bool back_here = false, back_to_chat = false, loading = false;
  // A window of its history away from the newest: the way down wanted.
  bool detached = false;
  friend bool operator==(const chat_ways&, const chat_ways&) = default;
};
// Which of the two lists a list's answers are of.
struct chat_list_tag {};
struct aside_list_tag {};
// A row's item: its key, the facts it is made from, and what making it
// takes there and then.
using bubble_item = std::tuple<std::string, bubble_facts, const conversation*, const bubble_needs*, bool>;
// What the timeline makes its window of: a chat's timeline, or a thread's
// root and answers, read where the chats model keeps them; each window's rows
// worked out at once -- their runs, who has read up to each, what each one's
// quote says now.
struct timeline_rows {
  using Told = timeline_told;
  [[nodiscard]] static const conversation* chat_of(const chats_model& now, const Told& told) {
    if (!told.of)
      return nullptr;
    const auto* in = now.root().accounts.find(told.of->account);
    return in ? in->conversations.find(told.of->id) : nullptr;
  }
  // The thread's root and answers, or the chat's timeline: kept as they are,
  // seen, not copied -- the root found among what the chat holds. Where the
  // chat shows its threads' answers in the timeline too (room events: thread
  // answers), the timeline and every thread's answers in one order, by
  // where each is in time -- each a pointer into where the chat keeps it.
  struct seen {
    const message* root = nullptr;
    const std::vector<message>* answers = nullptr;
    const std::vector<message>* timeline = nullptr;
    const std::vector<const message*>* merged = nullptr;
    [[nodiscard]] std::size_t size() const {
      if (merged)
        return merged->size();
      return timeline ? timeline->size() : (root ? 1u : 0u) + (answers ? answers->size() : 0u);
    }
    [[nodiscard]] const message& at(std::size_t i) const {
      if (merged)
        return *(*merged)[i];
      if (timeline)
        return (*timeline)[i];
      if (root)
        return i == 0 ? *root : (*answers)[i - 1];
      return (*answers)[i];
    }
  };
  [[nodiscard]] static seen seen_of(const chats_model& now, const Told& told) {
    const conversation* chat = chat_of(now, told);
    if (!chat)
      return {};
    bool kept_aside = false;
    each_aside_of(*chat, [&](const std::vector<message>& list) { kept_aside = kept_aside || !list.empty(); });
    if (!told.aside && told.filter.shows(room_event::kept_aside{}) && kept_aside)
      return {.merged = &merged_of(now, told, *chat)};
    if (!told.aside)
      return {.timeline = &chat->timeline};
    return {.root = held_message(*chat, *told.aside), .answers = aside_for(*chat, *told.aside)};
  }
  // The chat's timeline and its threads' answers in one order, made again
  // only where the chat changed since (its revision): pointers into where it
  // keeps them, which a change may move.
  [[nodiscard]] static const std::vector<const message*>& merged_of(const chats_model& now, const Told& told, const conversation& chat) {
    struct made {
      skiff::model::Revision at = 0;
      std::vector<const message*> all;
    };
    thread_local std::map<const conversation*, made> kept;
    if (kept.size() > 64)
      kept.clear();
    made& one = kept[&chat];
    const auto at = revision(now, told);
    if (one.at == at && !one.all.empty())
      return one.all;
    one.at = at;
    // The timeline in its own order -- as it is shown without the threads:
    // re-sorted by where each was placed, a message placed as it arrived
    // stood under one sent after it (the user's) -- and the answers, in
    // time's order, each put before the first of it that comes after them.
    const auto when = [](const message* said) { return said->local_order.value_or(said->at); };
    std::vector<const message*> answers;
    each_aside_of(chat, [&](const std::vector<message>& list) {
      answers.append_range(list | std::views::transform([](const message& said) { return &said; }));
    });
    std::ranges::stable_sort(answers, {}, when);
    one.all.clear();
    one.all.reserve(chat.timeline.size() + answers.size());
    auto next = answers.begin();
    for (const message& said : chat.timeline) {
      const auto upto = std::ranges::find_if(next, answers.end(), [&](const message* answer) { return when(answer) >= when(&said); });
      one.all.append_range(std::ranges::subrange(next, upto));
      next = upto;
      one.all.push_back(&said);
    }
    one.all.append_range(std::ranges::subrange(next, answers.end()));
    return one.all;
  }
  static skiff::model::Revision revision(const chats_model& now, const Told& told) {
    if (!told.of)
      return 0;
    const auto* in = now.root().accounts.findItem(told.of->account);
    const auto* one = in ? in->fValue.conversations.findItem(told.of->id) : nullptr;
    // What its rows show moved, not the chat itself (who is typing).
    return one ? one->fValue.timeline_revision : 0;
  }
  static std::size_t count(const chats_model& now, const Told& told) { return seen_of(now, told).size(); }
  static std::string key(const chats_model& now, const Told& told, std::size_t i) { return seen_of(now, told).at(i).id; }
  static std::optional<std::size_t> index(const chats_model& now, const Told& told, const std::string& id) {
    const seen all = seen_of(now, told);
    // Each id looked at where it is, not copied: a thread of thousands had
    // all of them copied at every look.
    const auto at = std::ranges::find(std::views::iota(std::size_t{0}, all.size()), id,
                                      [&](std::size_t i) -> const std::string& { return all.at(i).id; });
    return *at < all.size() ? std::optional<std::size_t>(*at) : std::nullopt;
  }
  // Going on past what is held: a chat a window away from its newest (a
  // jump far back) -- the rest on the server, its next page asked for at the
  // list's bottom as history is at its top. Not a thread's answers.
  static bool goes_on(const chats_model& now, const Told& told) {
    const conversation* chat = chat_of(now, told);
    return chat && chat->detached && !told.aside;
  }
  // Come while the reader was away from the end, counted on the way down:
  // another's message the chat shows, not one's own nor an event it hides.
  // A chat a window away from its newest counts nothing: what comes after
  // its window is a page of what is older than the newest, not new.
  static bool counts(const chats_model& now, const Told& told, std::size_t i) {
    if (const conversation* chat = chat_of(now, told); chat && chat->detached && !told.aside)
      return false;
    const message& said = seen_of(now, told).at(i);
    return !said.outgoing && (!said.service || told.filter.shows(said.event_kind));
  }
  // The rooms each message names, worked out once for it: whether one has
  // come since is what makes its row again.
  [[nodiscard]] static const named_rooms& rooms_of(const conversation& in, const message& said, const model* now) {
    thread_local std::map<std::string, named_rooms> named;
    if (named.size() > 4096)
      named.clear();
    const auto found = named.find(said.id);
    if (found != named.end())
      return found->second;
    return named.emplace(said.id, rooms_named_in(in, said, now)).first->second;
  }
  // A message's first link, worked out once for its text: found anew for
  // every row of the window at every change of the chat -- its HTML read
  // whole, or its text scanned, eighty messages each time a receipt or a
  // typing notice came -- a slow board's frames went to it. Found again only
  // where its text is another (an edit).
  [[nodiscard]] static std::optional<std::string> link_of_row(const message& said) {
    struct found {
      std::string plain;
      std::optional<std::string> html;
      std::optional<std::string> link;
    };
    thread_local std::map<std::string, found> kept;
    if (kept.size() > 4096)
      kept.clear();
    if (const auto at = kept.find(said.id); at != kept.end() && at->second.plain == said.body.plain && at->second.html == said.body.html)
      return at->second.link;
    auto link = first_link_of(said);
    kept.insert_or_assign(said.id, found{said.body.plain, said.body.html, link});
    return link;
  }
  // Each plugin's marks over the messages shown (contract::row_marks), and
  // a row's of them.
  template <class... Features>
  static auto plugins_marks(const chat_flags_t& flags, const conversation& chat, const std::vector<const message*>& in_order,
                            const std::vector<bool>& shown, plugin_list<Features...>) {
    return std::tuple{marks_over(contract::row_marks{}, type_tag<Features>{}, flags, chat, in_order, shown)...};
  }
  template <class... Maps>
  static row_marks_t marks_on(const std::tuple<Maps...>& marks, const std::string& id) {
    return std::apply([&](const auto&... each) {
      return row_marks_t{[&](const auto& map) -> std::optional<typename std::remove_cvref_t<decltype(map)>::mapped_type> {
        const auto found = map.find(id);
        return found == map.end() ? std::nullopt : std::optional(found->second);
      }(each)...};
    }, marks);
  }
  static std::vector<bubble_item> items(const chats_model& now, const Told& told, std::size_t from, std::size_t to,
                                        const std::optional<std::string>& newest) {
    const conversation* chat = chat_of(now, told);
    const seen all = seen_of(now, told);
    if (!chat || told.needs == nullptr)
      return {};
    const model* program = told.needs->now;
    const auto shows = [&](const message& said) { return !said.service || told.filter.shows(said.event_kind); };
    const auto neighbour = [&](std::size_t i, bool forward) -> std::optional<std::size_t> {
      for (std::size_t j = i;;) {
        if (forward ? j + 1 >= all.size() : j == 0)
          return std::nullopt;
        j = forward ? j + 1 : j - 1;
        if (shows(all.at(j)))
          return j;
      }
    };
    const auto same = [&](std::size_t i, std::optional<std::size_t> j) {
      return j && !all.at(i).service && !all.at(*j).service && all.at(*j).sender == all.at(i).sender &&
             all.at(*j).outgoing == all.at(i).outgoing;
    };
    // What the plugins mark rows with, over the messages as they are and
    // whether each is shown (contract::row_marks).
    // From the window on, to the newest: what a mark on a row of the window
    // is worked out from -- a receipt on one of them, or on a newer message
    // (then on none of the window's). Over the whole chat -- every message
    // it holds, put in order and in a map by id at each change of the chat
    // -- a long chat's every receipt or message cost milliseconds.
    const std::size_t marked_from = from > 0 ? from - 1 : 0;
    const std::vector<const message*> in_order = std::views::iota(marked_from, all.size()) |
                                                 std::views::transform([&](std::size_t i) { return &all.at(i); }) | std::ranges::to<std::vector>();
    const std::vector<bool> shown_each = in_order | std::views::transform([&](const message* one) { return shows(*one); }) | std::ranges::to<std::vector>();
    const auto marks = plugins_marks(told.flags, *chat, in_order, shown_each, composition::providers<contract::row_marks, enabled_plugins>{});
    // Where the newest shown was: those after it have just come.
    std::optional<std::size_t> newest_at;
    if (newest)
      if (const auto at = index(now, told, *newest))
        newest_at = at;
    return std::views::iota(from, to) | std::views::transform([&](std::size_t i) {
             const message& said = all.at(i);
             bubble_facts facts{.said = said,
                                .first = !same(i, neighbour(i, false)),
                                .last = !same(i, neighbour(i, true)),
                                .events_shown = shows(said),
                                .unread_start = told.unread_from && said.id == *told.unread_from,
                                .flags = told.flags,
                                .frost = told.frost,
                                .looks = told.looks};
             if (const auto shown_above = head_message_of(said)) {
               const message* quoted = held_message(*chat, *shown_above);
               facts.quote_said = quoted ? std::optional(quoted->body) : std::nullopt;
               facts.quote_known = quoted != nullptr;
             }
             if (const auto link = link_of_row(said); link && program)
               facts.preview_known = program->previews.contains(*link);
             facts.marks = marks_on(marks, said.id);
             if (program)
               facts.rooms_come = rooms_of(*chat, said, program).come(*program);
             // Come in moving: newer than the newest it showed, shown -- not an
             // event the room hides -- and not one's own coming back under the
             // server's id.
             const bool acknowledged = said.outgoing && spl::visit(spl::overloaded{[](const delivery::sent&) { return true; },
                                                                                  [](const auto&) { return false; }},
                                                                   said.delivery);
             const bool arrives = newest_at && i > *newest_at && shows(said) && !acknowledged;
             return bubble_item{said.id, std::move(facts), chat, told.needs, arrives};
           }) | std::ranges::to<std::vector>();
  }
};
// A row of the window made from its item.
struct make_bubble_row {
  auto operator()(const bubble_item& item) const {
    const auto& [id, facts, in, needs, arrives] = item;
    return message_row(*needs, *in, facts, needs->now, arrives);
  }
};
// Where in a row the stretch of its text a quote of it pointed at is: what a
// jump with a quote aims at -- its words found by their mark.
struct locate_in_row {
  template <class Row>
  std::optional<float> operator()(const Row& row, const std::string& fragment) const {
    const bubble_words_t* text = words_in(const_cast<Row&>(row));
    if (!text)
      return std::nullopt;
    const auto at = std::string_view(text->text()).find(fragment);
    if (fragment.empty() || at == std::string_view::npos)
      return std::nullopt;
    return text->bounds().fTop - row.bounds().fTop + text->lineTopOf(at);
  }
};
// The messages, as a window of the list the program says: a chat's, or a
// thread's (Tag tells their answers apart). Want: the part of the shown model
// it is told by.
// Rows being selected: a press on one selects it or lets it go, a drag
// across them a span of them (the list's ListSpan).
inline constexpr auto selecting = [](const message_marks& marks) { return !marks.selected.empty(); };
// A builder: built where the program's rules are known -- the chat's column,
// the threads' panel built where it is put -- its rows then built under them.
// PLANE: the theme's colours, for the messages drawn into a plane of the
// host's where it gives one (the display engine's layers on the system on
// seL4): drawn there once, on the theme's chat colour, and scrolled by the
// display engine -- not the window drawn again at every step. The wallpaper
// is not behind them there; elsewhere nothing changes.
template <class Want, class Tag>
auto timeline_list(const palette* plane = nullptr) {
  return skiff::compose::Builder{[plane]<class Rules>(const Rules& rules) {
    namespace c = skiff::compose;
    // Its rows built under the rules it is built under: each row a builder
    // (its bubble a piece), made into a row as the list makes it.
    using maker = c::built_maker<make_bubble_row, Rules>;
    using row_t = c::built_row_t<make_bubble_row, Rules, bubble_item>;
    auto list = c::WindowFrom<timeline_rows, chats_model, std::string, bubble_facts, row_t, maker, locate_in_row, Tag>(
        maker{make_bubble_row{}, rules});
    list.setCopiesOnScroll(false);
    if (plane)
      list.setUsesLayer(true, &plane->chat);  // read as it is drawn: the theme may change
    // The window filling the box spanned_for puts it in: a scroll view has no
    // size of its own, and said none it was laid out 0 by 0 -- its rows made,
    // every one 0 wide, and the chat empty.
    list.apply({.fill = true});
    std::get<0>(list.fChildren).apply({.fillX = true, .autoSize = scene::axes::kY,
                                        .padding = {8.0f, kListSide, 8.0f, kListSide}});
    // The selection's wrapper kept concrete -- the name on the list inside it:
    // named, the wrapper was held through a table outside a release build,
    // and held so it never took a press on a row (a click in selection mode
    // selected nothing; a drag neither).
    // Built here, under the rules the list is built under: spanned_for makes
    // a builder, and what this builder builds is a node.
    return c::built(c::spanned_for<message_marks>(selecting, SKIFF_NAMED(timeline_list, skiff::bind::Bound<Want, decltype(list)>(std::move(list)))),
                    rules);
  }};
}

// The loader's cross: the message jumped to no longer looked for.
struct stop_jump_act {
  using Answer = ::mux::ui::request::stop_jump;
  ::mux::ui::request::stop_jump operator()() const { return {}; }
};
// The plugins' buttons over the list's corner (contract::list_corner), in
// their order -- Telegram's heart and @, for one.
template <class List>
struct corner_buttons;
template <class... Features>
struct corner_buttons<plugin_list<Features...>> {
  template <class Feature>
  static auto button_of(const palette& colours) -> decltype(extend(contract::list_corner{}, type_tag<Feature>{}, colours)) {
    static_assert(requires { extend(contract::list_corner{}, type_tag<Feature>{}, colours); },
                  composition::broken<contract::list_corner, Feature>());
    return extend(contract::list_corner{}, type_tag<Feature>{}, colours);
  }
  static auto made(const palette& colours) {
    return skiff::compose::column(skiff::compose::vbox(10.0f) | skiff::compose::content_x | skiff::compose::content_y, button_of<Features>(colours)...);
  }
};
using corner_plugins = corner_buttons<composition::providers<contract::list_corner, enabled_plugins>>;
// The buttons over the list's bottom right corner, stacked: the plugins'
// (Telegram's heart and @), the way back to the chat a jump left, and
// "\u2193", back to the newest (or a way back in this chat first), with
// how many came meanwhile.
// What shows each is read from what the program says (chat_ways); "\u2193"
// is told by the list (with_way_down: its fourth part).
MUX_INLINE_IN_RELEASE auto list_corner(const palette& colours) {
  namespace c = skiff::compose;
  const scene::Spec plate{.width = 42.0f, .height = 42.0f, .cornerRadius = 21.0f, .background = colours.sidebar,
                          .hoverBackground = colours.chosen, .border = scene::Border{colours.band, 1.0f}};
  return SKIFF_NAMED(list_corner, c::column(c::vbox(10.0f) | c::content_x | c::content_y | c::with({.place = scene::anchor::kBottomRight, .x = -18.0f, .y = -12.0f}),
                   corner_plugins::made(colours),
                   c::shown_for<chat_ways>([](const chat_ways& now) { return now.back_to_chat; },
                       c::onClick(request::return_to_chat{},
                                  c::column(c::vbox(0.0f, plate), c::styled({.fill = true}, nodes::Icon(shape_of(icon::back{}), colours.text))))),
                   c::shown_for<way_down_shown>([](const way_down_shown& now) { return now.wanted; },
                       c::onClick(request::jump_to_end{},
                                  c::column(c::vbox(0.0f, plate),
                                            c::styled({.fill = true}, nodes::Icon(shape_of(icon::down{}), colours.text)),
                                            count_badge_for<way_down_shown>(colours, [](const way_down_shown& now) { return now.unseen; }))))));
}
// The chat's messages over its wallpaper -- the theme's gradient and
// Telegram's pattern, a colour, a picture -- with the corner over them, and
// the loader turning in the middle while a jump is on its way. The list is
// told by the program and answers it (timeline_list); the wallpaper is put
// by what shows the chat (show_wallpaper_on, its first part).
// The chat's background behind its messages, as the program says: the
// chosen chat's, as its levels say -- not there where the window's
// background is behind all of it -- at the window's opacity.
struct chat_backdrop_shown {
  config::wallpaper_t wallpaper = config::wallpaper::theme{};
  bool hidden = false;
  float opacity = 1.0f;
  friend bool operator==(const chat_backdrop_shown&, const chat_backdrop_shown&) = default;
};
MUX_INLINE_IN_RELEASE auto chat_area(const ui_needs& n) {
  namespace c = skiff::compose;
  wallpaper_t backdrop;
  backdrop.apply({.place = scene::anchor::kTopLeft, .fill = true});
  auto wall = c::applied<chat_backdrop_shown>([](const chat_backdrop_shown& now) { return now; },
      [at = &n](wallpaper_t& node, const chat_backdrop_shown& now) {
        node.setVisible(!now.hidden);
        node.setOpacity(now.opacity);
        show_wallpaper_on(node, now.wallpaper, *at->colours, *at->looks);
      },
      std::move(backdrop));
  auto list = c::projected<chat_ways>([](const chat_ways& now) { return now.back_here || now.detached; },
      c::with_way_down(c::vbox(0.0f) | c::fill_x | c::fill_y, timeline_list<chat_told, chat_list_tag>(n.colours), list_corner(*n.colours),
                       [](bool wanted, std::size_t unseen) { return request::way_down{wanted, unseen}; }));
  auto loading = c::shown_for<chat_ways>([](const chat_ways& now) { return now.loading; },
      c::styled({.place = scene::anchor::kCentre}, widgets::RadialLoader<stop_jump_act>(44.0f, {})));
  return SKIFF_NAMED(chat_area, c::column(c::vbox(0.0f) | c::fill_x | c::grow_y, std::move(wall), std::move(list), std::move(loading)));
}
using chat_area_t = decltype(chat_area(std::declval<const ui_needs&>()));

}  // namespace mux::ui
