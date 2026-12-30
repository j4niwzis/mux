// SPDX-License-Identifier: AGPL-3.0-only
// mux.proto.xmpp.client against a scripted server on the loopback: connected, the roster
// read into conversations, a chat message with its delay, presence, a
// roster push, and the end of the stream -- all as mux.core's changes.
import std;
import splice;
import mux.core;
import mux.net;
import mux.proto.xmpp.client;
import mux.protocols;
import gtest;

#include "gtest/gtest-macros.h"

namespace {

std::string server_header(std::string_view id) {
  return "<?xml version='1.0'?><stream:stream xmlns='jabber:client' xmlns:stream='http://etherx.jabber.org/streams' "
         "id='" + std::string(id) + "' from='example.com' version='1.0'>";
}

const std::string script =
    server_header("s1") +
    "<stream:features><mechanisms xmlns='urn:ietf:params:xml:ns:xmpp-sasl'>"
    "<mechanism>PLAIN</mechanism></mechanisms></stream:features>"
    "<success xmlns='urn:ietf:params:xml:ns:xmpp-sasl'/>" + server_header("s2") +
    "<stream:features><bind xmlns='urn:ietf:params:xml:ns:xmpp-bind'/></stream:features>"
    "<iq type='result' id='bind_1'><bind xmlns='urn:ietf:params:xml:ns:xmpp-bind'>"
    "<jid>user@example.com/mux</jid></bind></iq>"
    // The server's disco#info, asked first: no archive (XEP-0313). Each
    // answer to what was asked of the server comes from it: tern takes an
    // answer only from the address asked (RFC 6120, 8.2.3).
    "<iq type='result' id='tern-1' from='example.com'><query xmlns='http://jabber.org/protocol/disco#info'>"
    "<identity category='server' type='im'/></query></iq>"
    "<iq type='result' id='tern-2' from='example.com'><query xmlns='http://jabber.org/protocol/disco#items'/></iq>"
    "<iq type='result' id='tern-3' from='example.com'><query xmlns='http://jabber.org/protocol/disco#info'/></iq>"
    "<iq type='result' id='tern-4'><query xmlns='jabber:iq:roster'>"
    "<item jid='nurse@example.com' subscription='both' name='Nurse'/>"
    "<item jid='romeo@example.net' subscription='both'/></query></iq>"
    "<iq type='result' id='tern-5'><pubsub xmlns='http://jabber.org/protocol/pubsub'>"
    "<items node='urn:xmpp:bookmarks:1'><item id='balcony@rooms.example.com'>"
    "<conference xmlns='urn:xmpp:bookmarks:1' name='The Balcony' autojoin='true'><nick>user</nick></conference>"
    "</item></items></pubsub></iq>"
    "<presence from='balcony@rooms.example.com'/>"
    "<message from='balcony@rooms.example.com' type='groupchat'><subject>Balcony subject</subject></message>"
    "<presence from='balcony@rooms.example.com/juliet'><x xmlns='http://jabber.org/protocol/muc#user'>"
    "<item affiliation='owner' role='moderator'/></x></presence>"
    "<presence from='balcony@rooms.example.com/user'><x xmlns='http://jabber.org/protocol/muc#user'>"
    "<item affiliation='member' role='participant'/><status code='110'/></x></presence>"
    "<message from='balcony@rooms.example.com/juliet' type='groupchat' id='g1'>"
    "<body>Wherefore art thou?</body></message>"
    "<message from='romeo@example.net/orchard' to='user@example.com/mux' type='chat' id='m1'>"
    "<body>Shall I hear more?</body>"
    "<delay xmlns='urn:xmpp:delay' stamp='2026-09-26T17:00:00Z'/></message>"
    "<presence from='romeo@example.net/orchard'><show>away</show><status>below the balcony</status></presence>"
    "<iq type='set' id='push1'><query xmlns='jabber:iq:roster'>"
    "<item jid='juliet@example.com' subscription='to'/></query></iq>"
    "</stream:stream>";

TEST(Xmpp, AScriptedSession) {
  mux::net::loop running;
  auto tls = mux::net::client_tls();
  mux::net::listener server(running);
  std::string heard;
  running.spawn([&] {
    mux::net::stream wire(running, tls, server.accept());
    wire.write(script);
    wire.flush();
    for (auto it = wire.input().begin(); it != std::default_sentinel; ++it)
      heard += *it;
  });
  std::vector<mux::change_t> said;
  mux::model model;
  auto sink = [&](mux::change_t one) {
    model.apply(one);
    said.push_back(std::move(one));
  };
  mux::proto::xmpp::client::account account(running, tls,
                             {.address = "user@example.com",
                              .password = "pencil",
                              .resource = "mux",
                              .host = "127.0.0.1",
                              .port = server.port(),
                              .plain_without_tls = true},
                             sink);
  account.start();
  running.spawn([&] {
    running.sleep(std::chrono::milliseconds(100));
    account.stop();
  });
  running.run();

  const mux::account_id me{mux::protocol::xmpp{}, "user@example.com"};
  // Connecting, online, and offline at the end of the stream.
  std::vector<mux::connection_t> states;
  for (const auto& one : said)
    spl::visit(spl::overloaded{[&](const mux::change::connection_changed& changed) { states.push_back(changed.state); },
                               [](const auto&) {}},
               one);
  EXPECT_EQ(states, (std::vector<mux::connection_t>{mux::connection::connecting{}, mux::connection::online{},
                                                    mux::connection::offline{}}));
  ASSERT_TRUE(model.accounts().contains(me));
  const mux::account& kept = model.accounts().at(me);
  // The roster, and the push that added Juliet.
  ASSERT_TRUE(kept.conversations.contains("nurse@example.com"));
  EXPECT_EQ(kept.conversations.at("nurse@example.com").name, "Nurse");
  EXPECT_TRUE(kept.conversations.contains("juliet@example.com"));
  // Romeo's message, in his conversation, at the time it was first sent.
  const mux::conversation* romeo = model.find({me, "romeo@example.net"});
  ASSERT_NE(romeo, nullptr);
  ASSERT_EQ(romeo->timeline.size(), 1u);
  EXPECT_EQ(romeo->timeline[0].body.plain, "Shall I hear more?");
  EXPECT_EQ(romeo->timeline[0].id, "m1");
  EXPECT_EQ(std::format("{:%FT%T}", romeo->timeline[0].at), "2026-09-26T17:00:00.000");
  // His presence, while the stream was up; the stream ended, it is not known
  // any more.
  std::vector<mux::presence> his;
  for (const auto& one : said)
    spl::visit(spl::overloaded{[&](const mux::change::presence_changed& changed) {
                                 if (changed.contact == "romeo@example.net")
                                   his.push_back(changed.now);
                               },
                               [](const auto&) {}},
               one);
  ASSERT_FALSE(his.empty());
  EXPECT_EQ(his.front().state, mux::availability_t{mux::availability::away{}});
  EXPECT_EQ(his.front().status, "below the balcony");
  ASSERT_TRUE(kept.presences.contains("romeo@example.net"));
  EXPECT_EQ(kept.presences.at("romeo@example.net").state, mux::availability_t{mux::availability::offline{}});
  // The room bookmarked: in the list, joined, its occupants its members,
  // and Juliet's message in it, from her.
  const mux::conversation* balcony = model.find({me, "balcony@rooms.example.com"});
  ASSERT_NE(balcony, nullptr);
  EXPECT_EQ(balcony->name, "The Balcony");
  EXPECT_EQ(balcony->topic, "Balcony subject");
  EXPECT_FALSE(std::ranges::any_of(balcony->members, [](const auto& m) { return m.id == "balcony@rooms.example.com"; }));
  ASSERT_EQ(balcony->members.size(), 2u);
  EXPECT_EQ(balcony->members[0].name, "juliet");
  EXPECT_EQ(balcony->members[0].role, "owner");
  EXPECT_EQ(balcony->members[1].name, "user");
  ASSERT_TRUE(balcony->theirs.get_if<mux::proto::xmpp::muc_room>() != nullptr);
  EXPECT_TRUE(balcony->theirs.get_if<mux::proto::xmpp::muc_room>()->joined);
  ASSERT_EQ(balcony->timeline.size(), 1u);
  EXPECT_EQ(balcony->timeline[0].sender, "balcony@rooms.example.com/juliet");
  EXPECT_EQ(balcony->timeline[0].body.plain, "Wherefore art thou?");
  EXPECT_FALSE(balcony->timeline[0].outgoing);
  EXPECT_NE(heard.find("urn:xmpp:bookmarks:1"), std::string::npos) << heard;
  EXPECT_NE(heard.find("http://jabber.org/protocol/muc"), std::string::npos) << heard;
  EXPECT_NE(heard.find("balcony@rooms.example.com/user"), std::string::npos) << heard;
  // What the client said: PLAIN, the roster asked for, the push answered,
  // presence.
  EXPECT_NE(heard.find("mechanism='PLAIN'"), std::string::npos) << heard;
  EXPECT_NE(heard.find("jabber:iq:roster"), std::string::npos) << heard;
  EXPECT_NE(heard.find("id=\"push1\""), std::string::npos) << heard;
  EXPECT_NE(heard.find("<presence"), std::string::npos) << heard;
}


TEST(Xmpp, ReconnectsAndDeliversMessagesWithoutAccountSelection) {
  mux::net::loop running;
  auto tls = mux::net::client_tls();
  mux::net::listener server(running);
  std::vector<std::string> connections;
  running.spawn([&] {
    for (int attempt = 0; attempt != 2; ++attempt) {
      mux::net::stream wire(running, tls, server.accept());
      auto replay = script;
      if (attempt == 1) replay.replace(replay.find("id='m1'"), 7, "id='m2'");
      wire.write(replay);
      wire.flush();
      connections.emplace_back();
      for (auto it = wire.input().begin(); it != std::default_sentinel; ++it)
        connections.back() += *it;
    }
  });
  mux::model model;
  const mux::account_id other{mux::protocol::matrix{}, "@other:example.org"};
  model.apply(mux::change::connection_changed{other, mux::connection::online{}});
  auto sink = [&](mux::change_t one) { model.apply(one); };
  mux::proto::xmpp::client::account account(running, tls,
      {.address = "user@example.com", .password = "pencil", .host = "127.0.0.1",
       .port = server.port(), .plain_without_tls = true}, sink);
  account.start();
  account.start(); // An enabled account has only one recovery fiber.
  running.spawn([&] {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    const mux::account_id me{mux::protocol::xmpp{}, "user@example.com"};
    const auto delivered = [&] {
      const auto* chat = model.find({me, "romeo@example.net"});
      return chat && std::ranges::any_of(chat->timeline, [](const auto& message) { return message.id == "m2"; });
    };
    while (!delivered() && std::chrono::steady_clock::now() < until)
      running.sleep(std::chrono::milliseconds(10));
    account.stop();
    server.close();
  });
  running.run();
  ASSERT_EQ(connections.size(), 2u);
  for (const auto& heard : connections)
    EXPECT_NE(heard.find("balcony@rooms.example.com/user"), std::string::npos);
  const mux::account_id me{mux::protocol::xmpp{}, "user@example.com"};
  const auto* chat = model.find({me, "romeo@example.net"});
  ASSERT_NE(chat, nullptr);
  EXPECT_TRUE(std::ranges::any_of(chat->timeline, [](const auto& message) { return message.id == "m2"; }));
  EXPECT_TRUE(model.accounts().contains(other));
}

TEST(Xmpp, DisablingDuringBackoffStopsConnectionAttempts) {
  mux::net::loop running;
  auto tls = mux::net::client_tls();
  mux::net::listener unused(running);
  const auto port = unused.port();
  unused.close();
  int attempts = 0;
  auto sink = [&](mux::change_t one) {
    spl::visit(spl::overloaded{
        [&](const mux::change::connection_changed& changed) {
          spl::visit(spl::overloaded{[&](mux::connection::connecting) { ++attempts; }, [](const auto&) {}}, changed.state);
        }, [](const auto&) {}}, one);
  };
  mux::proto::xmpp::client::account account(running, tls,
      {.address = "user@example.com", .password = "pencil", .host = "127.0.0.1",
       .port = port, .plain_without_tls = true}, sink);
  account.start();
  running.spawn([&] {
    running.sleep(std::chrono::milliseconds(100));
    account.stop();
  });
  running.run();
  EXPECT_EQ(attempts, 1);
}

}  // namespace

TEST(XmppSettings, ValidatesServerFormConstraints) {
  using namespace mux::proto::xmpp;
  const auto validate = [](const muc_field& field, std::initializer_list<std::string> values) {
    return validate_muc_value(field, values);
  };
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind::boolean{}}, {"1"}));
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind::boolean{}, .required = true}, {"0"}));
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind::boolean{}}, {"false"}));
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind::boolean{}}, {"true"}));
  EXPECT_TRUE(validate(muc_field{.kind = muc_kind::boolean{}}, {"perhaps"}));
  EXPECT_TRUE(validate(muc_field{.kind = muc_kind::boolean{}}, {}));
  EXPECT_TRUE(validate(muc_field{.required = true}, {""}));
  EXPECT_TRUE(validate(muc_field{}, {"one", "two"}));
  const muc_field list{.kind = muc_kind::list_multi{},
      .options = {{"Members", "members"}, {"Moderators", "moderators"}}};
  EXPECT_FALSE(validate(list, {"members", "moderators"}));
  EXPECT_TRUE(validate(list, {"everyone"}));
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind::hidden{}, .required = true}, {}));
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind::fixed{}, .required = true}, {}));
  EXPECT_FALSE(validate(muc_field{.kind = muc_kind_of("future-field"), .required = true}, {}));
}

TEST(XmppSettings, RolesAndUploadUseServerFacts) {
  using namespace mux;
  proto::xmpp::state state{.online = true};
  EXPECT_FALSE(proto::xmpp::can_upload(state));
  state.upload = true;
  EXPECT_TRUE(proto::xmpp::can_upload(state));
  conversation chat{.id = {account_id{protocol::xmpp{}, "me@example.org"}, "room@conference.example.org"}, .kind = conversation_kind::group{}};
  proto::xmpp::muc_room room{.nick = "me", .affiliation = "admin", .role = "moderator", .joined = true,
      .people = {{"juliet@example.org", "juliet", "member", "participant"}, {"owner@example.org", "owner", "owner", "moderator"}}};
  chat.theirs = room;
  EXPECT_TRUE(proto::xmpp::person_rights(state, chat, "room@conference.example.org/juliet").kick);
  EXPECT_TRUE(proto::xmpp::person_rights(state, chat, "room@conference.example.org/juliet").ban);
  EXPECT_FALSE(proto::xmpp::person_rights(state, chat, "room@conference.example.org/owner").kick);
  EXPECT_FALSE(proto::xmpp::person_rights(state, chat, "room@conference.example.org/owner").ban);
  room.role = "visitor"; chat.theirs = room;
  EXPECT_FALSE(proto::xmpp::chat_rights(state, chat).post);
  room.role = "participant"; room.joined = false; chat.theirs = room;
  EXPECT_FALSE(proto::xmpp::chat_rights(state, chat).post);
}

TEST(XmppSettings, PasswordDependsOnProtectionWithoutTrustingAnswerMetadata) {
  using namespace mux::proto::xmpp;
  const muc_field protection{.var = "muc#roomconfig_passwordprotectedroom",
      .kind = muc_kind::boolean{}, .values = {"0"},
      .use = muc_field_use_of("muc#roomconfig_passwordprotectedroom")};
  const muc_field password{.var = "muc#roomconfig_roomsecret", .kind = muc_kind::text_private{},
      .required = true, .use = muc_field_use_of("muc#roomconfig_roomsecret")};
  const std::vector<muc_field> original{protection, password};
  auto answers = original;
  EXPECT_FALSE(muc_password_protected(original, answers));
  EXPECT_FALSE(muc_field_applicable(password.use, muc_password_protected(original, answers)));
  answers[0].values = {"1"};
  answers[0].use = muc_field_use::general{};
  EXPECT_TRUE(muc_password_protected(original, answers));
  EXPECT_TRUE(muc_field_applicable(password.use, muc_password_protected(original, answers)));
  EXPECT_TRUE(muc_field_applicable(protection.use, false));
  EXPECT_TRUE(muc_field_applicable(muc_field_use_of("server-custom-field"), false));
}
