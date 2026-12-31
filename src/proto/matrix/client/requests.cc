// SPDX-License-Identifier: AGPL-3.0-only
// mux.proto.matrix.client:requests -- What the window asks of an account: messages sent, edited, removed, reactions, reads, history, typing, joining, members.
export module mux.proto.matrix.client:requests;

import std;
import loom.media;
import splice.bytes;
import chevron.escape;
import splice;
import knot;
import loom.api;
import loom.ev;
import loom.state;
import loom.cs.joining;
import loom.cs.leaving;
import loom.cs.login;
import loom.cs.message_pagination;
import loom.cs.room_event_by_timestamp;
import loom.cs.event_context;
import loom.cs.receipts;
import loom.cs.redaction;
import loom.cs.users;
import loom.cs.relations;
import loom.cs.room_summary;
import loom.cs.list_public_rooms;
import loom.cs.directory;
import loom.cs.capabilities;
import loom.cs.space_hierarchy;
import loom.cs.room_send;
import loom.cs.rooms;
import loom.cs.room_state;
import loom.cs.content_repo;
import loom.cs.authed_content_repo;
import loom.cs.create_room;
import loom.cs.account_data;
import loom.cs.pushrules;
import loom.cs.kicking;
import loom.cs.banning;
import loom.cs.inviting;
import loom.cs.sync;
import loom.cs.typing;
import loom.cs.wellknown;
import loom.cs.profile;
import loom.cs.device_management;
import mux.config;
import mux.core;
import mux.http;
import mux.net;
import loom.cs.pusher;
import mux.logic.formatting;
import :account;

// The members defined here are declared in :account, and exported there.
namespace mux::proto::matrix::client {

// What a push server says of its Matrix gateway (UnifiedPush's gateway
// discovery): {"unifiedpush":{"gateway":"matrix"}} where it has one.
struct gateway_said {
  struct unifiedpush_t {
    std::optional<std::string> gateway;
    friend consteval auto json_schema(knot::type<unifiedpush_t>) { return knot::schema<unifiedpush_t>(); }
  };
  std::optional<unifiedpush_t> unifiedpush;
  friend consteval auto json_schema(knot::type<gateway_said>) { return knot::schema<gateway_said>(); }
};

template <class Sink>
void account<Sink>::cut_long_poll() {
  if (!waking_ || !waking_->alive || !long_poll_)
    return;
  waking_->woke = true;
  long_poll_->abort();
}

template <class Sink>
void account<Sink>::sync_now() {
  this->cut_long_poll();
}

template <class Sink>
void account<Sink>::set_pusher(std::optional<std::string> endpoint) {
  push_endpoint_ = std::move(endpoint);
  if (!push_endpoint_) {
    pushed_to_.reset();
    return;
  }
  if (api_ && token_ && pushed_to_ != push_endpoint_)
    this->register_pusher();
}

template <class Sink>
void account<Sink>::register_pusher() {
  if (!push_endpoint_ || !api_)
    return;
  pushed_to_ = push_endpoint_;
  this->spawn_guarded([this, endpoint = *push_endpoint_] {
    // The endpoint's own gateway, where its push server says it has one --
    // ntfy's does; else UnifiedPush's public one.
    static constexpr std::string_view kPath = "/_matrix/push/v1/notify";
    std::string gateway = std::string("https://matrix.gateway.unifiedpush.org") + std::string(kPath);
    if (const auto where = http::url::parse(endpoint)) {
      try {
        http::connection asking(*loop_, *tls_, http::url{.host = where->host, .port = where->port, .path = {}}, how_.proxy);
        const auto got = asking.request("GET", kPath, {}, std::nullopt, std::chrono::seconds(20));
        std::optional<gateway_said> said;
        if (got.status == 200)
          if (auto read = knot::try_read<gateway_said>(got.body))
            said = std::move(*read);
        // Read once, here: whether it is a Matrix gateway.
        const bool own = said && said->unifiedpush && said->unifiedpush->gateway == std::optional<std::string>("matrix");
        if (own)
          gateway = where->origin() + std::string(kPath);
      } catch (const net::failure& failed) {
        log(id_, "push: the endpoint's server not asked for its gateway ({}); the public one used", failed.what());
      }
    }
    using data_t = loom::cs::post_pusher::body_t::pusher_data_t;
    const auto set = perform(*api_, loom::cs::post_pusher{
                                        .body = {.pushkey = endpoint,
                                                 .kind = "http",
                                                 // The name mux owns on the session bus (mux.dbus's kAppId).
                                                 .app_id = "io.github.j4niwzis.mux",
                                                 .app_display_name = "mux",
                                                 .device_display_name = "mux",
                                                 .lang = "en",
                                                 .data = data_t{.url = gateway,
                                                                .format = data_t::format_t{data_t::format_values::event_id_only{}}},
                                                 // Beside this account's others, and other accounts' on one endpoint.
                                                 .append = true}});
    if (!set) {
      log(id_, "push: the server did not take the pusher: {}", set.error().said());
      pushed_to_.reset();
      return;
    }
    log(id_, "push: the server pushes through {}", gateway);
  });
}

template <class Sink>
auto account<Sink>::id() const noexcept -> const account_id& { return id_; }

template <class Sink>
void account<Sink>::start() {
  this->spawn_guarded([this] { run(); });
}

template <class Sink>
void account<Sink>::stop() { stopping_ = true; }

template <class Sink>
void account<Sink>::mark_read(std::string room, std::string event) {
  this->spawn_guarded([this, room = std::move(room), event = std::move(event)] {
    if (api_)
      (void)perform(*api_, loom::cs::post_receipt{.room_id = room,
                                                  .receipt_type = loom::cs::post_receipt::receipt_type_values::m_read{},
                                                  .event_id = event});
  });
}

template <class Sink>
void account<Sink>::load_older(std::string room, std::string from, std::uint64_t generation) {
  this->spawn_guarded([this, room = std::move(room), from = std::move(from), generation] {
    if (!api_)
      return;
    const conversation_id in{id_, room};
    // No token: from the room's newest, back.
    std::optional<std::string> at = from.empty() ? std::nullopt : std::optional<std::string>(from);
    // The room's start is where the server gives no token to go on from. An
    // empty page with a token on is not
    // it: the server left out what the reader may not see -- the history
    // before they joined, events it filters -- and says where to go on from
    // (the spec's /messages; Element pages on). Taken for the start, it was
    // kept on disk as the room's beginning, and the chat never paged back
    // again (a tester's: scrolled to the top, nothing older came, until a
    // reply jumped to opened a window there). Gone on from a few such pages
    // in a row; past them, the token said, to go on from as the reader
    // scrolls up again -- never paged for ever on one ask.
    constexpr int kEmptyPagesAtOnce = 10;
    for (int page = 0;; ++page) {
      auto got = perform(*api_, loom::cs::get_room_events{.room_id = room,
                                                          .from = at,
                                                          .dir = loom::cs::get_room_events::dir_values::b{},
                                                          .limit = 40});
      if (!got) {
        log(id_, "history of {}: {}", room, got.error().said());
        // Nothing came: said, with the token it was asked from, so that the
        // program pages back another way (from the oldest held message's
        // context) -- said nothing, it asked with the same token for good,
        // every ask refused, and the chat stood at its top until a reply
        // jumped to brought a token of its own.
        if (at)
          sink_(change::history_position{in, at, generation});
        return;
      }
      log(id_, "history of {}: {} event{}", room, got->chunk.size(), got->chunk.size() == 1 ? "" : "s");
      for (const auto& one : got->chunk)  // newest first: each goes before the rest
        event(in, one, placement::at_start{generation});
      // No token to go on from: the start, as the spec says.
      if (!got->end) {
        sink_(change::history_position{in, std::nullopt, generation});
        return;
      }
      // The token it was asked from given back: nothing further now -- not
      // the start, which is said by giving none. Taken for it, the mark was
      // kept on disk as the room's beginning and the chat never paged back
      // again (a server that answers a token from /context so): the same
      // token said, asked again as the reader scrolls up again.
      if (got->end == at) {
        sink_(change::history_position{in, got->end, generation});
        return;
      }
      if (!got->chunk.empty() || page + 1 == kEmptyPagesAtOnce) {
        sink_(change::history_position{in, got->end, generation});
        return;
      }
      at = got->end;
    }
  });
}

// The first message of a room from a time on, on the account's fiber, as
// straight-line code: its server asked (MSC3030's timestamp_to_event);
// where it cannot say, the room paged back from its newest, a page at a
// time, until a page reaches before then -- the earliest seen from then on.
template <class Sink>
void account<Sink>::find_message_at(std::string room, std::int64_t at) {
  this->spawn_guarded([this, room = std::move(room), at] {
    if (!api_)
      return;
    const conversation_id in{id_, room};
    using by_time = loom::cs::get_event_by_timestamp;
    if (const auto got = perform(*api_, by_time{.room_id = room, .ts = at, .dir = by_time::dir_values::f{}}, std::chrono::seconds(60),
                                 http::lane::background)) {
      sink_(change::message_found_at{in, got->event_id});
      return;
    }
    using paged = loom::cs::get_room_events;
    std::optional<std::string> from;
    std::optional<std::string> found;
    for (int pages = 0; pages < 50; ++pages) {
      // In the pool's background lane: a message sent meanwhile never waits
      // behind the pages.
      const auto page = perform(*api_, paged{.room_id = room, .from = from, .dir = paged::dir_values::b{}, .limit = 100},
                                std::chrono::seconds(60), http::lane::background);
      if (!page)
        break;
      // Newest first: past the first from before then, the last seen from
      // then on is the one.
      for (const auto& one : page->chunk) {
        if (one.origin_server_ts < at) {
          sink_(change::message_found_at{in, found});
          return;
        }
        found = one.event_id;
      }
      if (page->chunk.empty() || !page->end || page->end == from)
        break;
      from = page->end;
    }
    sink_(change::message_found_at{in, found});
  });
}

template <class Sink>
void account<Sink>::load_older_before(std::string room, std::string event) {
  this->spawn_guarded([this, room = std::move(room), event = std::move(event)] {
    if (!api_)
      return;
    // With what is before it, not nothing: asked for none (limit 0), a
    // server may say no token either, and the chat never paged back from its
    // oldest held message -- every ask the same refusal. What it gives before
    // the message is put before it; its token, gone on from.
    const auto around = perform(*api_, loom::cs::get_event_context{.room_id = room, .event_id = event, .limit = 40});
    if (!around) {
      log(id_, "history of {}: nothing before {}: {}", room, event, around.error().said());
      return;
    }
    const conversation_id in{id_, room};
    // Newest first, each before the rest: given newest first.
    if (around->events_before)
      for (const auto& one : *around->events_before)
        this->event(in, one, placement::at_start{});
    log(id_, "history of {}: {} event{} before {}", room, around->events_before ? around->events_before->size() : 0,
        around->events_before && around->events_before->size() == 1 ? "" : "s", event);
    if (around->start)
      this->load_older(room, *around->start);
  });
}

// MSC4027 labels, beside the relation: stable and interoperable unstable names.
struct reaction_shortcode {
  std::string shortcode, unstable;
  friend consteval auto json_schema(knot::type<reaction_shortcode>) {
    return knot::schema<reaction_shortcode>().member<"shortcode">(knot::key("shortcode"))
        .member<"unstable">(knot::key("com.beeper.reaction.shortcode"));
  }
};

// What a link preview says of the page (Open Graph).
struct link_facts {
  std::optional<std::string> site;
  std::optional<std::string> title;
  std::optional<std::string> description;
  std::optional<std::string> image;
};

using power_levels_content = loom::ev::m_room_power_levels_content_t;

// The server a room is reached through: the one its ID names (rooms before
// version 12 have one), else this account's own.
template <class Sink>
std::string account<Sink>::server_of(const std::string& room) const {
  const auto colon = room.find(':');
  if (colon != std::string::npos)
    return room.substr(colon + 1);
  const auto own = id_.address.find(':');
  return own == std::string::npos ? std::string() : id_.address.substr(own + 1);
}

template <class Sink>
void account<Sink>::set_room_state(const std::string& room, std::string type, const auto& content, std::string key) {
  auto done = this->perform(*api_, loom::cs::set_room_state_with_key{.room_id = room, .event_type = type, .state_key = std::move(key), .body = as_body(content)});
  if (!done)
    log(id_, "could not set {} in {}: {}", type, room, done.error().said());
}

template <class Sink>
void account<Sink>::manage(std::string room, room_action_t action) {
  this->spawn_guarded([this, room = std::move(room), action = std::move(action)] {
    if (!api_)
      return;
    const auto set = [&](std::string type, const auto& content) { this->set_room_state(room, std::move(type), content); };
    const auto told = [&](const char* what, auto done) { this->told_failing(room, what, done); };
    spl::visit(
        spl::overloaded{
            [&](const room_action::rename& one) {
              loom::ev::m_room_name_content_t content;
              content.name = one.name;
              set("m.room.name", content);
            },
            [&](const room_action::retopic& one) {
              loom::ev::m_room_topic_content_t content;
              content.topic = one.topic;
              set("m.room.topic", content);
            },
            [&](const room_action::invite& one) {
              const auto done = perform(*api_, loom::cs::invite_user{.room_id = room, .body = {.user_id = one.user}});
              if (done) sink_(change::notice{id_, "Room invitation", "An invitation was sent to " + one.user + "."});
              else sink_(change::refused{id_, "Could not invite " + one.user + ": " + done.error().said()});
            },
            [&](const room_action::kick& one) {
              told("remove", perform(*api_, loom::cs::kick{.room_id = room, .body = {.user_id = one.user, .reason = one.reason}}));
            },
            [&](const room_action::ban& one) {
              told("ban", perform(*api_, loom::cs::ban{.room_id = room, .body = {.user_id = one.user, .reason = one.reason}}));
            },
            [&](const room_action::unban& one) {
              told("unban", perform(*api_, loom::cs::unban{.room_id = room, .body = {.user_id = one.user}}));
            }},
        action);
  });
}

template <class Sink>
void account<Sink>::fetch_room_settings(std::string room) {
  this->spawn_guarded([this, room = std::move(room)] {
    proto::matrix::management_loaded out{{id_, room}};
    if (!api_) { out.error = "The account is not connected."; sink_(std::move(out)); return; }
    const auto failure = [&](const auto& got) { if (!got) out.error += got.error().said() + "\n"; };
    const auto aliases = perform(*api_, loom::cs::get_local_aliases{.room_id = room});
    if (aliases) out.data.local_aliases = aliases->aliases; else failure(aliases);
    const auto visibility = perform(*api_, loom::cs::get_room_visibility_on_directory{.room_id = room});
    if (visibility && visibility->visibility) {
      using values = loom::cs::get_room_visibility_on_directory::response_t::visibility_values;
      out.data.directory = spl::visit(spl::overloaded{[](values::public_) { return true; }, [](const auto&) { return false; }}, *visibility->visibility);
    } else failure(visibility);
    const auto capabilities = perform(*api_, loom::cs::get_capabilities{});
    if (capabilities && capabilities->capabilities.m_room_versions) {
      const auto& versions = *capabilities->capabilities.m_room_versions;
      out.data.versions = versions.available | std::views::keys | std::ranges::to<std::vector<std::string>>();
      out.data.default_version = versions.default_;
    } else failure(capabilities);
    const auto tags = perform(*api_, loom::cs::get_room_state_with_key{
        .room_id = room, .event_type = "in.cinny.room.power_level_tags", .state_key = ""});
    if (tags) {
      const auto typed = knot::try_read<std::map<std::string, proto::matrix::power_tag>>(tags->text);
      if (typed) out.data.tags = *typed;
    }
    const auto members = perform(*api_, loom::cs::get_members_by_room{.room_id = room});
    if (members && members->chunk) {
      const auto mapped = (*members->chunk) | std::views::transform([&](const auto& event) {
        using namespace proto::matrix;
        return spl::visit(spl::overloaded{[&](const loom::ev::m_room_member_content_t& content) -> std::optional<managed_member> {
          if (!event.state_key) return std::nullopt;
          using values = loom::ev::m_room_member_content_t::membership_values;
          const auto status = spl::visit(spl::overloaded{
              [](values::join) -> membership_view_t { return membership_view::joined{}; },
              [](values::invite) -> membership_view_t { return membership_view::invited{}; },
              [](values::ban) -> membership_view_t { return membership_view::banned{}; },
              [](values::knock) -> membership_view_t { return membership_view::knocked{}; },
              [&](values::leave) -> membership_view_t { return event.sender == *event.state_key ? membership_view_t{membership_view::left{}} : membership_view_t{membership_view::kicked{}}; },
              [](const std::string&) -> membership_view_t { return membership_view::unknown{}; }}, content.membership);
          return managed_member{*event.state_key, content.displayname.value_or(*event.state_key), content.avatar_url, status, event.origin_server_ts};
        }, [](const auto&) -> std::optional<managed_member> { return std::nullopt; }}, event.content.data());
      });
      out.data.members = mapped | std::views::filter([](const auto& member) { return member.has_value(); }) | std::views::transform([](const auto& member) { return *member; }) | std::ranges::to<std::vector<proto::matrix::managed_member>>();
    } else failure(members);
    if (const auto kept = state_.joined.find(room); kept != state_.joined.end()) {
    }
    sink_(std::move(out));
  });
}

// What Matrix changes of a room beyond what every protocol does.
template <class Sink>
void account<Sink>::change_room(std::string room, proto::matrix::room_change_t change) {
  this->spawn_guarded([this, room = std::move(room), change = std::move(change)] {
    if (!api_) {
      sink_(proto::matrix::management_saved{{id_, room}, change, "The account is not connected."});
      return;
    }
    std::string error;
    std::optional<proto::matrix::managed_state_event> saved_state;
    const auto set = [&](std::string type, const auto& content, std::string key = {}) {
      if (!error.empty()) return;
      const auto done = perform(*api_, loom::cs::set_room_state_with_key{
          .room_id = room, .event_type = std::move(type), .state_key = std::move(key), .body = as_body(content)});
      if (!done) error = done.error().said();
    };
    // The room's power levels as they are now: what a change is made on.
    const auto power_levels = [&] {
      const auto got = perform(*api_, loom::cs::get_room_state_with_key{
          .room_id = room, .event_type = "m.room.power_levels", .state_key = ""});
      if (!got) { error = got.error().said(); return power_levels_content{}; }
      const auto typed = knot::try_read<power_levels_content>(got->text);
      if (!typed) { error = "The room's power levels could not be read."; return power_levels_content{}; }
      return *typed;
    };
    const auto told = [&](const char*, const auto& done) { if (!done) error = done.error().said(); };
    spl::visit(
        spl::overloaded{
            [&](const proto::matrix::room_change::set_join_rule& one) {
              loom::ev::m_room_join_rules_content_t content;
              content.join_rule = std::string(spl::visit([](const auto& of) { return word_of(of); }, one.rule));
              content.allow = allow_of(one.rule);
              set("m.room.join_rules", content);
            },
            [&](const proto::matrix::room_change::set_history& one) {
              loom::ev::m_room_history_visibility_content_t content;
              content.history_visibility = std::string(spl::visit([](auto of) { return word_of(of); }, one.rule));
              set("m.room.history_visibility", content);
            },
            // A say given: the room's power levels as they are, with it.
            [&](const proto::matrix::room_change::set_power& one) {
              power_levels_content content = power_levels();
              if (!content.users)
                content.users.emplace();
              content.users->insert_or_assign(one.user, static_cast<std::int64_t>(one.level));
              set("m.room.power_levels", content);
            },
            // Encryption on, as Element turns it on.
            [&](const proto::matrix::room_change::encrypt&) {
              loom::ev::m_room_encryption_content_t content;
              content.algorithm = loom::ev::m_room_encryption_content_t::algorithm_values::m_megolm_v1_aes_sha2{};
              set("m.room.encryption", content);
            },
            // What a thing done asks: the power levels as they are, with it.
            [&](const proto::matrix::room_change::set_need& one) {
              power_levels_content content = power_levels();
              const auto top = [&](std::optional<std::int64_t> power_levels_content::* member) {
                content.*member = static_cast<std::int64_t>(one.level);
              };
              spl::visit(spl::overloaded{[&](power_need::default_role) { top(&power_levels_content::users_default); },
                                    [&](power_need::send_messages) { top(&power_levels_content::events_default); },
                                    [&](power_need::change_settings) { top(&power_levels_content::state_default); },
                                    [&](power_need::invite) { top(&power_levels_content::invite); },
                                    [&](power_need::kick) { top(&power_levels_content::kick); },
                                    [&](power_need::ban) { top(&power_levels_content::ban); },
                                    [&](power_need::redact) { top(&power_levels_content::redact); },
                                    [&](power_need::notify_everyone) {
                                      if (!content.notifications)
                                        content.notifications.emplace();
                                      content.notifications->room = static_cast<std::int64_t>(one.level);
                                    },
                                    [&]<sends_state Need>(Need) {
                                      if (!content.events)
                                        content.events.emplace();
                                      content.events->insert_or_assign(std::string(Need::event),
                                                                       static_cast<std::int64_t>(one.level));
                                    }},
                         one.need);
              set("m.room.power_levels", content);
            },
            // Upgraded: the server makes the new room and tombstones this one.
            [&](const proto::matrix::room_change::upgrade& one) {
              told("upgrade", perform(*api_, loom::cs::upgrade_room{.room_id = room, .body = {.new_version = one.version, .additional_creators = one.creators}}));
            },
            // Any kind of event's: by its type, in the power levels' events.
            [&](const proto::matrix::room_change::set_event_need& one) {
              power_levels_content content = power_levels();
              if (!content.events)
                content.events.emplace();
              content.events->insert_or_assign(one.event, static_cast<std::int64_t>(one.level));
              set("m.room.power_levels", content);
            },
            [&](const proto::matrix::room_change::set_state_event& one) {
              // Developer-authored content is validated at the request boundary;
              // unknown fields stay opaque rather than entering the room model.
              if (!knot::try_read<std::map<std::string, knot::raw>>(one.json)) {
                error = "The content must be a JSON object.";
                return;
              }
              const auto done = perform(*api_, loom::cs::set_room_state_with_key{
                  .room_id = room, .event_type = one.type, .state_key = one.key, .body = knot::raw{one.json}});
              told("save state event", done);
              if (done) {
                const auto event = perform(*api_, loom::cs::get_one_room_event{.room_id = room, .event_id = done->event_id});
                if (event) {
                  saved_state = proto::matrix::managed_state_event{one.type, one.key, knot::to_pretty_json_string(*event),
                      knot::to_pretty_json_string(event->content)};
                  if (auto joined = state_.joined.find(room); joined != state_.joined.end())
                    joined->second.state.events.insert_or_assign(std::pair{one.type, one.key}, *event);
                }
              }
            },
            [&](const proto::matrix::room_change::set_profile& one) {
              if (one.name) { loom::ev::m_room_name_content_t content; content.name = *one.name; set("m.room.name", content); }
              if (one.topic) { loom::ev::m_room_topic_content_t content; content.topic = *one.topic; set("m.room.topic", content); }
              if (one.avatar) { loom::ev::m_room_avatar_content_t content; content.url = *one.avatar; set("m.room.avatar", content); }
            },
            [&](const proto::matrix::room_change::set_addresses& one) {
              loom::ev::m_room_canonical_alias_content_t content;
              content.alias = one.main;
              content.alt_aliases = one.published | std::views::filter([&](const auto& alias) { return !one.main || alias != *one.main; }) | std::ranges::to<std::vector<std::string>>();
              set("m.room.canonical_alias", content);
            },
            [&](const proto::matrix::room_change::create_alias& one) {
              told("create address", perform(*api_, loom::cs::set_room_alias{.room_alias = one.alias, .body = {.room_id = room}}));
            },
            [&](const proto::matrix::room_change::delete_alias& one) {
              told("delete address", perform(*api_, loom::cs::delete_room_alias{.room_alias = one.alias}));
            },
            [&](const proto::matrix::room_change::delete_aliases& one) {
              for (const auto& alias : one.aliases) {
                if (error.empty()) told("delete address", perform(*api_, loom::cs::delete_room_alias{.room_alias = alias}));
              }
            },
            [&](const proto::matrix::room_change::set_directory& one) {
              using body = loom::cs::set_room_visibility_on_directory::body_t;
              body content;
              content.visibility = one.published ? body::visibility_t{body::visibility_values::public_{}} : body::visibility_t{body::visibility_values::private_{}};
              told("publish room", perform(*api_, loom::cs::set_room_visibility_on_directory{.room_id = room, .body = content}));
            },
            [&](const proto::matrix::room_change::set_tags& one) { set("in.cinny.room.power_level_tags", one.tags); },
            [&](const proto::matrix::room_change::set_permissions& one) {
              auto content = power_levels();
              const auto assign = [&](auto before, auto after, auto& target) { if (before != after) target = after; };
              assign(one.before.users_default, one.after.users_default, content.users_default);
              assign(one.before.events_default, one.after.events_default, content.events_default);
              assign(one.before.state_default, one.after.state_default, content.state_default);
              assign(one.before.invite, one.after.invite, content.invite);
              assign(one.before.kick, one.after.kick, content.kick);
              assign(one.before.ban, one.after.ban, content.ban);
              assign(one.before.redact, one.after.redact, content.redact);
              if (one.before.notify_room != one.after.notify_room) {
                if (!content.notifications) content.notifications.emplace();
                content.notifications->room = one.after.notify_room;
              }
              // Remove only explicitly deleted overrides; keep concurrent server additions.
              for (const auto& item : one.before.events) {
                if (content.events && !one.after.events.contains(item.first)) content.events->erase(item.first);
              }
              for (const auto& item : one.after.events) {
                const auto was = one.before.events.find(item.first);
                if (was == one.before.events.end() || was->second != item.second) {
                  if (!content.events) content.events.emplace();
                  content.events->insert_or_assign(item.first, item.second);
                }
              }
              set("m.room.power_levels", content);
            },
            // Listed in the space, keyed by the room: through its own
            // server where its ID names one, else through this account's.
            [&](const proto::matrix::room_change::add_child& one) {
              loom::ev::m_space_child_content_t content;
              content.via = {this->server_of(one.room)};
              set("m.space.child", content, one.room);
            },
            // No longer: its entry with no via, which the spec reads as none.
            [&](const proto::matrix::room_change::remove_child& one) {
              set("m.space.child", loom::ev::m_space_child_content_t{}, one.room);
            },
            [&](const proto::matrix::room_change::answer_knock& one) {
              if (one.accept)
                told("accept", perform(*api_, loom::cs::invite_user{.room_id = room, .body = {.user_id = one.user}}));
              else
                told("decline", perform(*api_, loom::cs::kick{.room_id = room, .body = {.user_id = one.user}}));
            }},
        change);
    // A knock answered changes nothing the settings read: the room's sync
    // says the rest.
    const bool reread = error.empty() && spl::visit(spl::overloaded{[](const proto::matrix::room_change::answer_knock&) { return false; },
                                                                    [](const auto&) { return true; }}, change);
    sink_(proto::matrix::management_saved{{id_, room}, change, std::move(error), std::move(saved_state)});
    if (reread) this->fetch_room_settings(room);
  });
}

// Sound actions are read once at the protocol boundary. Other tweaks stay
// opaque and survive an edit, as do all unrelated push rules.
struct sound_action {
  std::string set_tweak;
  std::optional<knot::raw> value;
  knot::raw rest;
  friend consteval auto json_schema(knot::type<sound_action>) { return knot::schema<sound_action>().member<"rest">(knot::rest); }
};
inline std::vector<knot::raw> with_sound(std::vector<knot::raw> actions, bool sound) {
  std::erase_if(actions, [](const knot::raw& raw) {
    const auto tweak = knot::try_read<sound_action>(raw.text);
    return tweak && tweak->set_tweak == "sound";
  });
  if (sound) actions.push_back(knot::raw{R"({"set_tweak":"sound","value":"default"})"});
  return actions;
}
template <class Sink>
void account<Sink>::set_notifications(std::optional<std::string> room, mux::notification_choices choices,
                                      mux::notification_choices effective) {
  pending_notifications_.insert_or_assign(room, notification_edit{choices, effective, ++notification_revision_});
  flush_notifications();
}
template <class Sink>
void account<Sink>::flush_notifications() {
  if (!api_ || notifications_busy_ || pending_notifications_.empty()) return;
  notifications_busy_ = true;
  this->spawn_guarded([this] {
    struct finished { bool& busy; ~finished() { busy = false; } } done{notifications_busy_};
    while (api_ && !pending_notifications_.empty()) {
      const auto ready = std::ranges::find_if(pending_notifications_, [](const auto& entry) {
        return entry.second.retry_at <= std::chrono::steady_clock::now();
      });
      if (ready == pending_notifications_.end()) return;
      const auto [room, edit] = *ready;
      if (!save_notifications(room, edit.own, edit.effective)) {
        const auto latest = pending_notifications_.find(room);
        if (latest == pending_notifications_.end() || latest->second.revision != edit.revision) continue;
        if (latest->second.failures == 0)
          sink_(change::notice{id_, "Notifications", "Some notification settings could not be saved on the server. They will be retried."});
        auto& failed = latest->second;
        failed.failures = std::min(failed.failures + 1, 6u);
        failed.retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(std::min(300u, 5u << failed.failures));
        continue;
      }
      const auto current = pending_notifications_.find(room);
      if (current != pending_notifications_.end() && current->second.revision == edit.revision)
        pending_notifications_.erase(current);
    }
  });
}
template <class Sink>
bool account<Sink>::save_notifications(std::optional<std::string> room, mux::notification_choices choices,
                                       mux::notification_choices effective) {
    using put = loom::cs::set_push_rule;
    using enable = loom::cs::set_push_rule_enabled;
    using remove = loom::cs::delete_push_rule;
    bool success = true;
    const auto actions = with_sound({knot::raw{R"("notify")"}}, effective.sound.value_or(true));
    if (room) {
      // The override is above mention rules, so a muted room stays muted.
      const auto erase = [&](auto kind) {
        const auto done = perform(*api_, remove{.kind = kind, .rule_id = *room});
        if (!done && (!done.error().server || done.error().server->status != 404)) success = false;
      };
      // Mention and keyword rules precede room rules. Give their sound
      // tweaks a room-scoped standard override without changing their match.
      if (const auto rules = perform(*api_, loom::cs::get_push_rules_global{})) {
        const std::string prefix = "net.mux.room.sound." + *room + ".";
        if (rules->override_)
          for (const auto& rule : *rules->override_)
            if (rule.rule_id.starts_with(prefix)) {
              const auto deleted = perform(*api_, remove{.kind = remove::kind_values::override_{}, .rule_id = rule.rule_id});
              if (!deleted) success = false;
            }
        const bool own = choices.on || choices.mentions || choices.sound;
        if (own && effective.on.value_or(true)) {
          const auto shadow = [&](const auto& rules, bool content) {
            if (!rules) return;
            for (const auto& rule : (*rules) | std::views::reverse) {
              const bool notifies = rule.enabled && std::ranges::any_of(rule.actions, [](const knot::raw& raw) {
                const auto action = knot::try_read<std::string>(raw.text);
                return action && *action == "notify";
              });
              if (!notifies || (!content && !rule.default_)) continue;
              auto conditions = rule.conditions.value_or(std::vector<loom::cs::def::push_condition_t>{});
              if (content && rule.pattern) conditions.push_back({.kind = "event_match", .key = "content.body", .pattern = rule.pattern});
              conditions.push_back({.kind = "event_match", .key = "room_id", .pattern = *room});
              success = bool(perform(*api_, put{.kind = put::kind_values::override_{}, .rule_id = prefix + rule.rule_id,
                  .body = {.actions = with_sound(rule.actions, effective.sound.value_or(true)),
                  .conditions = std::move(conditions)}})) && success;
            }
          };
          // New user rules go below master automatically. Positioning
          // relative to a server-default rule is rejected by Matrix.
          shadow(rules->content, true);
          shadow(rules->override_, false);
        }
      } else success = false;
      erase(remove::kind_values::override_{});
      if (!choices.on && !choices.mentions && !choices.sound) erase(remove::kind_values::room{});
      else if (!effective.on.value_or(true)) {
        erase(remove::kind_values::room{});
        success = bool(perform(*api_, put{.kind = put::kind_values::override_{}, .rule_id = *room,
            .body = {.actions = {}, .conditions = std::vector<loom::cs::def::push_condition_t>{
                {.kind = "event_match", .key = "room_id", .pattern = *room}}}})) && success;
      } else success = bool(perform(*api_, put{.kind = put::kind_values::room{}, .rule_id = *room,
          .body = {.actions = effective.mentions.value_or(false) ? std::vector<knot::raw>{} : actions}})) && success;
    } else {
      success = bool(perform(*api_, enable{.kind = enable::kind_values::override_{}, .rule_id = ".m.rule.master",
          .body = {.enabled = !effective.on.value_or(true)}}));
      for (const std::string rule : {".m.rule.message", ".m.rule.encrypted", ".m.rule.room_one_to_one", ".m.rule.encrypted_room_one_to_one"}) {
        success = bool(perform(*api_, enable{.kind = enable::kind_values::underride{}, .rule_id = rule,
            .body = {.enabled = !effective.mentions.value_or(false)}})) && success;
      }
      // Read before editing: preserve highlight and future action types.
      if (const auto rules = perform(*api_, loom::cs::get_push_rules_global{})) {
        const auto update = [&](const auto& group, auto kind) {
          if (!group) return;
          for (const auto& rule : *group) {
            const bool notifies = std::ranges::any_of(rule.actions, [](const knot::raw& raw) {
              const auto action = knot::try_read<std::string>(raw.text);
              return action && *action == "notify";
            });
            if (rule.default_ && notifies)
              success = bool(perform(*api_, loom::cs::set_push_rule_actions{.kind = kind, .rule_id = rule.rule_id,
                  .body = {.actions = with_sound(rule.actions, effective.sound.value_or(true))}})) && success;
          }
        };
        update(rules->override_, loom::cs::set_push_rule_actions::kind_values::override_{});
        update(rules->underride, loom::cs::set_push_rule_actions::kind_values::underride{});
      } else success = false;
    }
    return success;
}

// A room encrypted from its first event: m.room.encryption in its initial
// state, as Element makes direct chats and private rooms -- never a first
// message in the clear while the state catches up.

inline std::vector<loom::cs::create_room::body_t::state_event_t> encrypted_from_the_start() {
  loom::ev::m_room_encryption_content_t content;
  content.algorithm = loom::ev::m_room_encryption_content_t::algorithm_values::m_megolm_v1_aes_sha2{};
  return {{.type = "m.room.encryption", .state_key = "", .content = knot::raw{knot::to_json_string(content)}}};
}

template <class Sink>
void account<Sink>::create_direct(std::string user) {
  this->spawn_guarded([this, user = std::move(user)] {
    if (!api_)
      return;
    auto made = perform(*api_, loom::cs::create_room{.body = {.invite = std::vector<std::string>{user},
                                                              .initial_state = encrypted_from_the_start(),
                                                              .preset = loom::cs::create_room::body_t::preset_values::trusted_private_chat{},
                                                              .is_direct = true}});
    if (!made) {
      log(id_, "could not start a chat with {}: {}", user, made.error().said());
      return;
    }
    this->remember_encrypted(made->room_id);
    // m.direct as it is, with the new room under its person.
    loom::client::direct_rooms_t direct = loom::client::direct_rooms(state_);
    direct[user].push_back(made->room_id);
    (void)perform(*api_, loom::cs::set_account_data{.user_id = id_.address, .type = "m.direct",
                                                    .body = as_body(direct)});
    sink_(change::room_created{{id_, made->room_id}});
  });
}

template <class Sink>
void account<Sink>::send_sticker(std::string room, mux::emote sticker, std::optional<std::string> reply_to) {
  this->spawn_sending([this, room = std::move(room), sticker = std::move(sticker), reply_to = std::move(reply_to)] {
    if (!api_)
      return;
    // As the spec has it: its words, and its info -- its size and type, by
    // which other clients size it before it comes.
    loom::ev::m_sticker_content_t content;
    content.body = sticker.body.empty() ? sticker.shortcode : sticker.body;
    content.url = sticker.url;
    content.info.w = sticker.w;
    content.info.h = sticker.h;
    content.info.size = sticker.size;
    content.info.mimetype = sticker.mimetype;
    if (reply_to)
      content.m_relates_to = loom::ev::m_sticker_content_t::m_relates_to_t{
          .m_in_reply_to = loom::ev::m_sticker_content_t::m_relates_to_t::m_in_reply_to_t{.event_id = *reply_to}};
    auto sent = this->send_room_event(loom::cs::send_message{.room_id = room,
                                                      .event_type = "m.sticker",
                                                      .txn_id = this->transaction(),
                                                      .body = as_body(content)},
                                      relates_to_of(content));
    if (!sent)
      log(id_, "could not send a sticker to {}: {}", room, sent.error().said());
  });
}

template <class Sink>
void account<Sink>::fetch_preview(std::string url) {
  this->spawn_guarded([this, url = std::move(url)] {
    if (!api_)
      return;
    // The authenticated endpoint (Matrix 1.11), and the old one where the
    // server has not that.
    std::optional<link_facts> facts;
    // The page's Open Graph facts, as loom read them with the answer.
    const auto facts_of = [](const auto& answer) {
      return link_facts{.site = answer.og_site_name, .title = answer.og_title, .description = answer.og_description,
                        .image = answer.og_image};
    };
    // Behind what the user waits on: the server reads the page itself, seconds
    // for each, and a chat opened on messages full of links had them hold
    // every connection -- its history, and a message sent, waited ten seconds.
    const auto unhurried = [&](const auto& asked) { return perform(*api_, asked, std::chrono::seconds(60), http::lane::background); };
    auto got = unhurried(loom::cs::get_url_preview_authed{.url = url});
    // Not that the page could not be read (a 502): asked again the old way,
    // each such link took twice as long, to fail the same.
    const bool unknown = !got && got.error().server && (got.error().server->status == 404 || got.error().server->status == 405);
    if (got)
      facts = facts_of(*got);
    else if (!unknown || !api_)
      return;
    else if (auto old = unhurried(loom::cs::get_url_preview{.url = url}))
      facts = facts_of(*old);
    else
      return;
    link_preview made{.site = facts->site.value_or(""),
                      .title = facts->title.value_or(""),
                      .description = facts->description.value_or("")};
    if (facts->image && loom::media::mxc_of(*facts->image))
      made.image = std::move(facts->image);
    if (made.title.empty() && made.description.empty())
      return;
    sink_(change::preview_loaded{url, std::move(made)});
  });
}

template <class Sink>
void account<Sink>::search_directory(std::string server, std::string query, std::optional<std::string> since) {
  this->spawn_guarded([this, server = std::move(server), query = std::move(query), since = std::move(since)] {
    if (!api_)
      return;
    using asked = loom::cs::query_public_rooms;
    auto got = perform(*api_, asked{.server = server.empty() ? std::nullopt : std::optional<std::string>(server),
                                    .body = {.limit = 50,
                                             .since = since,
                                             .filter = query.empty() ? std::nullopt
                                                                     : std::optional<asked::body_t::filter_t>(
                                                                           asked::body_t::filter_t{.generic_search_term = query})}});
    if (!got) {
      log(id_, "the directory of {}: {}", server.empty() ? std::string("the home server") : server, got.error().said());
      sink_(change::directory_listed{.by = id_, .server = server, .query = query, .more = since.has_value()});
      return;
    }
    std::vector<directory_room> rooms;
    for (const auto& one : got->chunk)
      rooms.push_back({.id = one.room_id,
                       .name = one.name.value_or(""),
                       .alias = one.canonical_alias.value_or(""),
                       .topic = one.topic.value_or(""),
                       .avatar = one.avatar_url,
                       .members = one.num_joined_members});
    sink_(change::directory_listed{.by = id_,
                                   .server = server,
                                   .query = query,
                                   .rooms = std::move(rooms),
                                   .next = got->next_batch,
                                   .more = since.has_value()});
  });
}

template <class Sink>
void account<Sink>::explore_space(std::string room) {
  this->spawn_guarded([this, room = std::move(room)] {
    if (!api_)
      return;
    auto got = perform(*api_, loom::cs::get_space_hierarchy{.room_id = room, .limit = 100, .max_depth = 1});
    if (!got) {
      log(id_, "the rooms of {}: {}", room, got.error().said());
      sink_(change::directory_listed{id_, "", "", {}, room});
      return;
    }
    // The space itself first in what the server says: its rooms after it.
    std::vector<directory_room> rooms;
    for (const auto& one : got->rooms)
      if (one.room_id != room)
        rooms.push_back({.id = one.room_id,
                         .name = one.name.value_or(""),
                         .alias = one.canonical_alias.value_or(""),
                         .topic = one.topic.value_or(""),
                         .avatar = one.avatar_url,
                         .members = one.num_joined_members,
                         .space = !one.children_state.empty() ||
                                  spl::visit([](auto of) { return of.is_space; },
                                                room_type_of(one.room_type ? std::optional<std::string_view>(*one.room_type) : std::nullopt))});
    log(id_, "the rooms of {}: {} listed, {} of them spaces", room, rooms.size(),
        std::ranges::count_if(rooms, [](const directory_room& one) { return one.space; }));
    sink_(change::directory_listed{id_, "", "", std::move(rooms), room});
  });
}

template <class Sink>
void account<Sink>::search_people(std::string term) {
  this->spawn_guarded([this, term = std::move(term)] {
    if (!api_)
      return;
    auto got = perform(*api_, loom::cs::search_user_directory{.body = {.search_term = term, .limit = 30}});
    std::vector<found_person> people;
    if (got)
      for (const auto& one : got->results)
        people.push_back({.id = one.user_id, .name = one.display_name.value_or(""), .avatar = one.avatar_url});
    else
      log(id_, "the user directory, for {}: {}", term, got.error().said());
    sink_(change::people_found{id_, term, std::move(people)});
  });
}

template <class Sink>
void account<Sink>::create_room(std::string name, std::string topic, bool open, std::string alias, bool federate,
                                bool encrypted, mux::room_place place) {
  this->spawn_guarded([this, name = std::move(name), topic = std::move(topic), open, alias = std::move(alias), federate,
                       encrypted, place = std::move(place)] {
    if (!api_)
      return;
    using made_t = loom::cs::create_room::body_t;
    // What it is made as: a space, where asked; one of this server's only,
    // where others are blocked -- Element's two switches, in its creation.
    loom::ev::m_room_create_content_t creation;
    if (!federate)
      creation.m_federate = false;
    if (place.make_space)
      creation.type = "m.space";
    // Its first state: encrypted, where asked; in a space, the space its
    // parent and, where the space's members may join it, the rule saying so.
    std::vector<made_t::state_event_t> first = encrypted && !place.make_space ? encrypted_from_the_start()
                                                                              : std::vector<made_t::state_event_t>{};
    if (place.space) {
      loom::ev::m_space_parent_content_t parent;
      parent.via = {this->server_of(*place.space)};
      parent.canonical = true;
      first.push_back({.type = "m.space.parent", .state_key = *place.space, .content = knot::raw{knot::to_json_string(parent)}});
      if (place.space_members && !open) {
        loom::ev::m_room_join_rules_content_t rule;
        rule.join_rule = loom::ev::m_room_join_rules_content_t::join_rule_values::restricted{};
        rule.allow = allow_of(proto::matrix::join_rule::restricted{{*place.space}});
        first.push_back({.type = "m.room.join_rules", .state_key = "", .content = knot::raw{knot::to_json_string(rule)}});
      }
    }
    auto made = perform(
        *api_, loom::cs::create_room{
                   .body = {.visibility = open ? made_t::visibility_t{made_t::visibility_values::public_{}}
                                               : made_t::visibility_t{made_t::visibility_values::private_{}},
                            .room_alias_name = alias.empty() ? std::nullopt : std::optional<std::string>(alias),
                            .name = name,
                            .topic = topic.empty() ? std::nullopt : std::optional<std::string>(topic),
                            // Element's "Block anyone not part of the server":
                            // the room's creation content, as the spec has it.
                            .creation_content = federate && !place.make_space
                                                    ? std::nullopt
                                                    : std::optional<knot::raw>(knot::raw{knot::to_json_string(creation)}),
                            .initial_state = first.empty() ? std::nullopt : std::optional(std::move(first)),
                            .preset = open ? made_t::preset_t{made_t::preset_values::public_chat{}}
                                           : made_t::preset_t{made_t::preset_values::private_chat{}}}});
    if (!made) {
      log(id_, "could not make the room {}: {}", name, made.error().said());
      return;
    }
    if (encrypted && !place.make_space)
      this->remember_encrypted(made->room_id);
    // Listed in its space, as Element lists one made there.
    if (place.space) {
      loom::ev::m_space_child_content_t child;
      child.via = {this->server_of(made->room_id)};
      this->set_room_state(*place.space, "m.space.child", child, made->room_id);
    }
    sink_(change::room_created{{id_, made->room_id}});
  });
}

}  // namespace mux::proto::matrix::client
