// SPDX-License-Identifier: AGPL-3.0-only
// mux.app.history: a chat's history -- kept on disk as it comes, with where
// what is on disk has gaps (message_store::gap_mark), and paged back from
// the disk where it has it, from the server past that. A part of the
// program: it owns its state, and reaches the rest through the services it
// is given.
export module mux.app.history;

import std;
import splice;
import knot;
import mux.composition;
import mux.plugins.types;
import mux.core;
import mux.proto;
import mux.protocols;
import mux.ui;
import mux.app.network;
import mux.app.workers;
import mux.app.store;
import mux.app.services;
import mux.app.requests;

export namespace mux::app {

class history_part {
 public:
  explicit history_part(services& shared) : s_(&shared) {}

  // A chat's reads and each plugin's part, read with its batch (prefetch).
  struct prefetched {
    message_store::reads reads;
    std::map<std::string, std::optional<std::string>> parts;
  };
  // What a batch of changes will restore (restore_reads), read before it is
  // taken -- every chat's reads and each plugin's part, opened at once on
  // every core. Read one by one as each chat's first change came, they were
  // the UI thread's, each a file opened through the vault: at a start, a
  // whole account's rooms in a row, every change of the first sync slower
  // for it on a slow board.
  void prefetch(const std::vector<mux::change_t>& changes) {
    if (s_->demo())
      return;
    const auto restored_by = [](const mux::change_t& one) -> std::optional<mux::conversation_id> {
      return spl::visit(spl::overloaded{[](const mux::change::conversation_updated& c) { return std::optional(c.id); },
                                        [](const mux::change::read_marker& c) { return std::optional(c.in); },
                                        [](const auto&) { return std::optional<mux::conversation_id>(); }},
                        one);
    };
    const auto ids = changes | std::views::transform(restored_by) | std::views::filter([&](const auto& id) {
                       return id && !reads_restored_.contains(*id) && !prefetched_.contains(*id);
                     }) | std::views::transform([](const auto& id) { return *id; }) | std::ranges::to<std::set>() |
                     std::ranges::to<std::vector>();
    std::vector<prefetched> read(ids.size());
    s_->work->each(ids.size(), [&](std::size_t i) {
      read[i].reads = s_->store->read_reads(ids[i]);
      this->prefetch_parts(ids[i], read[i], mux::composition::providers<mux::contract::chat_kept, mux::enabled_plugins>{});
    });
    for (auto [id, one] : std::views::zip(ids, read))
      prefetched_.insert_or_assign(id, std::move(one));
  }

  // Restore once before server receipts can replace the local marker.
  void restore_reads(const mux::conversation_id& in) {
    if (s_->demo() || reads_restored_.contains(in))
      return;
    const auto* chat = s_->model->find(in);
    if (!chat)
      return;
    reads_restored_.insert(in);
    // Read already with its batch (prefetch), else now.
    std::optional<prefetched> ready;
    if (const auto found = prefetched_.find(in); found != prefetched_.end()) {
      ready = std::move(found->second);
      prefetched_.erase(found);
    }
    auto saved = ready ? std::move(ready->reads) : s_->store->read_reads(in);
    const bool restore_me = !chat->read_up_to && saved.me.has_value();
    if (restore_me)
      s_->model->read_up_to(in, *saved.me);
    this->restore_parts(in, ready ? &*ready : nullptr, mux::composition::providers<mux::contract::chat_kept, mux::enabled_plugins>{});
  }

  void before(const mux::change_t& one) {
    spl::visit(spl::overloaded{
        [&](const mux::change::read_marker& c) { restore_reads(c.in); },
        [&](const auto& c) { this->parts_before(c, mux::composition::providers<mux::contract::chat_kept, mux::enabled_plugins>{}); }}, one);
  }

  // Each plugin's part of a chat kept on disk (contract::chat_kept): put back
  // as its change, as the chat is first opened.
  template <class... Features>
  void restore_parts(const mux::conversation_id& in, const prefetched* ready, mux::plugin_list<Features...>) {
    (this->template restore_part<Features>(in, ready), ...);
  }
  template <class Feature>
  void restore_part(const mux::conversation_id& in, const prefetched* ready) {
    using kept_t = typename decltype(chat_kept_type(mux::contract::chat_kept{}, mux::type_tag<Feature>{}))::type;
    const auto read_before = ready ? ready->parts.find(std::string(Feature::name)) : decltype(ready->parts)::const_iterator{};
    const auto text = ready && read_before != ready->parts.end() ? read_before->second : s_->store->read_part(in, Feature::name);
    if (!text)
      return;
    auto saved = knot::try_read<kept_t>(std::string_view(*text));
    if (!saved)
      return;
    s_->model->apply(mux::change_t{restored(mux::contract::chat_kept{}, mux::type_tag<Feature>{}, in, std::move(*saved))});
  }
  // A change a plugin's kept part follows (kept_after): its chat restored
  // first -- before the server's word replaces what was kept -- and its part
  // kept again after.
  template <class Feature, class Change>
    requires requires(const Change& c) { kept_after(mux::contract::chat_kept{}, mux::type_tag<Feature>{}, c); }
  void part_before(const Change& c) {
    this->restore_reads(kept_after(mux::contract::chat_kept{}, mux::type_tag<Feature>{}, c));
  }
  template <class Feature, class Change>
  void part_before(const Change&) {}
  template <class Feature, class Change>
    requires requires(const Change& c) { kept_after(mux::contract::chat_kept{}, mux::type_tag<Feature>{}, c); }
  void part_after(const Change& c) {
    const mux::conversation_id in = kept_after(mux::contract::chat_kept{}, mux::type_tag<Feature>{}, c);
    if (const mux::conversation* chat = s_->model->find(in))
      s_->store->keep_part(in, Feature::name, knot::to_json_string(kept_of(mux::contract::chat_kept{}, mux::type_tag<Feature>{}, *chat)));
  }
  template <class Feature, class Change>
  void part_after(const Change&) {}
  template <class Change, class... Features>
  void parts_before(const Change& c, mux::plugin_list<Features...>) {
    (this->template part_before<Features>(c), ...);
  }
  template <class Change, class... Features>
  void parts_after(const Change& c, mux::plugin_list<Features...>) {
    (this->template part_after<Features>(c), ...);
  }

  // A change the model was given, kept on disk as it says.
  void keep(const mux::change_t& one) {
    if (s_->demo())
      return;
    spl::visit(spl::overloaded{
        [&](const mux::change::conversation_updated& c) { restore_reads(c.id); },
        [&](const mux::change::conversation_removed& c) { reads_restored_.erase(c.id); },
        [](const auto&) {}}, one);
    // Where the history on disk has gaps, noted as it comes (see
    // message_store::gap_mark). A page from the server: the message it was
    // paged from now follows it, and before its oldest is the token it ended
    // at -- or the room's beginning. A first sync: before its first message
    // is its prev_batch. A window loaded around a message: its oldest, not
    // known to follow anything on disk. Too many marks cost only a request.
    spl::visit(
        spl::overloaded{
            [&](const mux::change::history_position& c) {
              // A page asked for a window no longer there: let go by the model
              // (window_generation), and by the gaps too -- read against the
              // window now, it was taken to close one it never reached.
              if (c.generation != 0 && c.generation != s_->model->window_generation(c.in) + 1)
                return;
              const mux::conversation* chat = s_->model->find(c.in);
              if (const auto paged = paging_from_.find(c.in); paged != paging_from_.end()) {
                auto& gaps = gaps_of(c.in);
                gaps.erase(paged->second);
                // The page reached what the disk had before it was asked for
                // (on_disk_, read then): the gap is closed, and the disk goes
                // on from there -- else every run's first page back left a
                // gap past which everything was asked of the server again.
                // A page that brought nothing older -- its oldest still the
                // one paged from -- reached nothing: the gap stays before it,
                // with where to go on from now. Taken for one that reached
                // the disk, it was closed, and the disk thought whole there.
                const auto known = on_disk_.find(c.in);
                const bool came = chat && !chat->timeline.empty() && chat->timeline.front().id != paged->second;
                const bool overlapped = came && known != on_disk_.end() && known->second.contains(chat->timeline.front().id);
                // Nothing older came from the token it was paged from: that
                // token is gone on from another way next time (fruitless_).
                // Given back as it was asked: refused, or nothing past it now.
                // (A new token after empty pages is gone on from as it says.)
                const auto asked = asked_token_.find(c.in);
                if (!came && c.from && asked != asked_token_.end() && asked->second == *c.from)
                  fruitless_.insert_or_assign(c.in, *c.from);
                else
                  fruitless_.erase(c.in);
                if (asked != asked_token_.end())
                  asked_token_.erase(asked);
                if (chat && !chat->timeline.empty() && !overlapped)
                  gaps.insert_or_assign(chat->timeline.front().id,
                                        message_store::gap_mark{.token = c.from, .start = !c.from.has_value(), .sure = true, .rule = message_store::gap_mark::kRule});
                paging_from_.erase(paged);
                this->changed(c.in);
              } else {
                // Not a page this part asked for: where to go on from, said
                // as a chat opens (XMPP's), before what comes next.
                sync_gap_.insert_or_assign(c.in, c.from);
              }
            },
            [&](const mux::change::sync_gap& c) { sync_gap_.insert_or_assign(c.in, std::optional<std::string>(c.from)); },
            [&](const mux::change::message_added& c) {
              spl::visit(spl::overloaded{
                                [&](mux::placement::at_end) {
                                  if (const auto pending = sync_gap_.find(c.message.in); pending != sync_gap_.end()) {
                                    gaps_of(c.message.in)
                                        .insert_or_assign(c.message.id, message_store::gap_mark{.token = pending->second,
                                                                                                .start = !pending->second,
                                                                                                .sure = true, .rule = message_store::gap_mark::kRule});
                                    sync_gap_.erase(pending);
                                    this->changed(c.message.in);
                                  }
                                },
                                [&](mux::placement::in_window) {
                                  // A window over history already on disk -- a jump back
                                  // to what was read before -- leaves no gap: what is
                                  // before it is there already, as it was. Only one
                                  // over what the disk did not have does. What the disk
                                  // has not known yet (read on a worker): not kept --
                                  // a gap too many costs only a request.
                                  const auto known = on_disk_.find(c.message.in);
                                  if (known == on_disk_.end())
                                    this->read_on_disk(c.message.in);
                                  const bool was_kept = known != on_disk_.end() && !known->second.insert(c.message.id).second;
                                  const mux::conversation* chat = s_->model->find(c.message.in);
                                  if (!was_kept && chat && !chat->timeline.empty() && chat->timeline.front().id == c.message.id) {
                                    gaps_of(c.message.in).insert_or_assign(c.message.id, message_store::gap_mark{});
                                    this->changed(c.message.in);
                                  }
                                },
                                [](const auto&) {}},
                            c.where);
            },
            [](const auto&) {}},
        one);
    const auto as_now = [&](const mux::conversation_id& in, const std::string& id) {
      if (const mux::conversation* chat = s_->model->find(in))
        if (const auto found = std::ranges::find(chat->timeline, id, &mux::message::id); found != chat->timeline.end())
          s_->store->record(*found);
    };
    // A message added is kept as it is now in the timeline -- or, where it is
    // not in it (it came live while the chat is a window elsewhere), as it
    // came: kept either way, or it would be lost on going back to the newest.
    const auto added = [&](const mux::change::message_added& c) {
      this->noting(c.message.in, c.message.id);
      // A message fetched for a quote is not history read in order: kept on
      // disk, it would be read back as though it were next to the rest.
      if (spl::visit(spl::overloaded{[](mux::placement::aside) { return true; }, [](const auto&) { return false; }},
                     c.where))
        return;
      // One that comes deleted is the server's copy, with nothing left of
      // what it said: recorded, it would be read back over the whole one on
      // disk. What is kept of it is marked and archived instead (program_core).
      if (c.message.redacted)
        return;
      const mux::conversation* chat = s_->model->find(c.message.in);
      const bool in_timeline =
          chat && std::ranges::find(chat->timeline, c.message.id, &mux::message::id) != chat->timeline.end();
      if (in_timeline)
        as_now(c.message.in, c.message.id);
      else if (!c.message.id.empty())
        s_->store->record(c.message);
    };
    spl::visit(spl::overloaded{[&](const mux::change::message_added& c) { added(c); },
                               [&](const mux::change::message_edited& c) { as_now(c.in, c.id); },
                               [&](const mux::change::message_encrypted& c) { as_now(c.in, c.id); },
                               [&](const mux::change::message_discarded& c) { s_->store->forget(c.in, c.id); },
                               [&](const mux::change::reaction_changed& c) { as_now(c.in, c.id); },
                               [&](const mux::change::read_marker& c) {
                                 if (const mux::conversation* chat = s_->model->find(c.in))
                                   s_->store->keep_reads(c.in, *chat);
                               },
                               [&](const mux::change::message_acknowledged& c) {
                                 s_->store->forget(c.in, c.local_id);
                                 as_now(c.in, c.id);
                               },
                               [](const auto&) {}},
               one);
    // And the plugins' parts of the chat it changed, where they are kept.
    spl::visit([&](const auto& c) { this->parts_after(c, mux::composition::providers<mux::contract::chat_kept, mux::enabled_plugins>{}); }, one);
  }

  // Older messages of a chat: from the disk while it has some from before
  // the oldest in memory, from the server past that.
  void apply(const request::load_older& one) {
    if (s_->demo())
      return;
    const mux::conversation* chat = s_->model->find(one.in);
    const auto before = chat && !chat->timeline.empty() ? chat->timeline.front().at
                                                        : message_store::time_point::max();
    const std::optional<std::string> front = chat && !chat->timeline.empty() ? std::optional(chat->timeline.front().id) : std::nullopt;
    // From the server: from the token of the gap before the message paged
    // from, where there is one -- else the one the model has.
    const auto from_server = [this](const mux::conversation_id& in, const std::optional<std::string>& paged_from,
                                    std::optional<std::string> from) {
      if (paged_from) {
        paging_from_.insert_or_assign(in, *paged_from);
        // What the disk has, before the page comes and is kept: whether it
        // reaches it is told by this -- read on a worker; not known by the
        // time the page comes, it is taken not to.
        this->read_on_disk(in);
        if (const auto gap = gaps_of(in).find(*paged_from); gap != gaps_of(in).end()) {
          if (gap->second.beginning())
            return;  // the room's beginning: nothing older anywhere
          if (gap->second.token)
            from = *gap->second.token;
        }
      }
      // Where its protocol pages back at all: an XMPP server with no
      // archive is not asked, to time out.
      if (!mux::proto::can_page_back(mux::ui::protocol_state_of(s_->ui, in.account)))
        return;
      // A token that brought nothing the last time -- refused, or given back
      // as it was asked: from before the oldest message held instead, where
      // the account finds a token of its own (a Matrix room's /context).
      // Asked again from it, the chat stood at its top for good.
      if (const auto spent = fruitless_.find(in); from && paged_from && spent != fruitless_.end() && spent->second == *from) {
        fruitless_.erase(spent);
        s_->net->load_older_before(in, *paged_from);
        return;
      }
      // No token to page back from: from before the oldest message held,
      // where the account can find where that is (a Matrix room's /context).
      if (from) {
        asked_token_.insert_or_assign(in, *from);
        // Tagged with the window it is asked for (model::window_generation):
        // a page that comes after another was put in its place is let go.
        s_->net->load_older(in, std::move(*from), s_->model->window_generation(in) + 1);
      }
      else if (paged_from)
        s_->net->load_older_before(in, *paged_from);
    };
    // A window of the history, where gaps were not kept for this chat: the
    // disk may not have what is next to it. From the server.
    this->gaps_of(one.in);  // read from its file, where it has one
    const bool gaps_known = gaps_kept_before_.contains(one.in);
    if (chat && chat->detached && !gaps_known) {
      from_server(one.in, front, one.from);
      return;
    }
    // The message paged from has a gap before it: nothing on disk follows.
    if (front && gaps_of(one.in).contains(*front)) {
      from_server(one.in, front, one.from);
      return;
    }
    s_->work->run([this, in = one.in, from = one.from, before, front, from_server]() -> workers::done_t {
      auto kept = s_->store->older(in, before, 100);
      return [this, in, from, front, from_server, kept = std::move(kept)]() mutable {
        // Read for the chat as it was asked, from its oldest then: where that
        // is no longer its oldest -- a window around a message jumped to put
        // in its place while the disk was read, slower on a slow board -- what
        // was read follows nothing it holds now, and put before it, it went
        // at the top of another stretch of the history, a gap hidden under
        // it. Let go: the list asks again at its top.
        if (const mux::conversation* now = s_->model->find(in);
            !now || (now->timeline.empty() ? std::optional<std::string>() : std::optional(now->timeline.front().id)) != front)
          return;
        // Up to the first gap from the newest: what is before it is not
        // known to follow.
        const auto& gaps = gaps_of(in);
        const auto cut = std::ranges::find_if(kept | std::views::reverse,
                                              [&](const mux::message& said) { return gaps.contains(said.id); });
        if (cut != (kept | std::views::reverse).end())
          kept.erase(kept.begin(), std::prev(cut.base()));
        // Those the timeline holds already: no page. Older by their time
        // than its first, though held -- come live with a clock behind, kept
        // where they came -- they were all the disk gave at the top of a
        // chat new to it; added again, they changed nothing, and every ask
        // read them again, the server never asked.
        if (const mux::conversation* held = s_->model->find(in))
          std::erase_if(kept, [&](const mux::message& said) { return std::ranges::contains(held->timeline, said.id, &mux::message::id); });
        if (kept.empty()) {
          from_server(in, front, from);
          return;
        }
        for (auto it = kept.rbegin(); it != kept.rend(); ++it)
          s_->model->apply(mux::change_t{mux::change::message_added{.message = std::move(*it), .where = mux::placement::at_start{}}});
        s_->refresh_due = true;
        // Nothing of it before the oldest held -- all of it folded into what
        // is there (reactions, edits, kept as messages of their own) or let go
        // by the chat: the same read again at every ask, the server never
        // asked, and the chat stood at its top (a tester’s, until a reply
        // jumped to went to the server). From the server, then.
        const mux::conversation* now = s_->model->find(in);
        const std::optional<std::string> first = now && !now->timeline.empty() ? std::optional(now->timeline.front().id) : std::nullopt;
        if (first == front)
          from_server(in, front, from);
      };
    });
  }
  // A window around a message jumped to, and a window paged forward.
  void apply(const request::load_context& one) {
    if (!s_->demo())
      s_->net->load_context(one.in, one.target);
  }
  void apply(const request::load_newer& one) {
    if (!s_->demo())
      s_->net->load_newer(one.in, one.from);
  }

 private:
  std::map<mux::conversation_id, prefetched> prefetched_;
  template <class... Features>
  void prefetch_parts(const mux::conversation_id& in, prefetched& into, mux::plugin_list<Features...>) const {
    (into.parts.insert_or_assign(std::string(Features::name), s_->store->read_part(in, Features::name)), ...);
  }
  // A chat's gaps, read from its file the first time.
  message_store::gaps_t& gaps_of(const mux::conversation_id& in) {
    auto found = gaps_.find(in);
    if (found == gaps_.end()) {
      auto read = s_->store->gaps(in);
      if (read)
        gaps_kept_before_.insert(in);
      found = gaps_.emplace(in, read.value_or(message_store::gaps_t{})).first;
    }
    return found->second;
  }
  void changed(const mux::conversation_id& in) {
    gaps_kept_before_.insert(in);
    s_->store->keep_gaps(in, gaps_of(in));
  }
  // The ids of a chat's messages on disk, read on a worker -- on the
  // window's thread, a big chat's whole file was parsed there, and Android
  // said the app was not responding. As they were when asked: what is kept
  // meanwhile (noting) taken out again, for it was not there before.
  void read_on_disk(const mux::conversation_id& in) {
    if (on_disk_.contains(in) || kept_while_reading_.contains(in))
      return;
    kept_while_reading_.emplace(in, std::set<std::string>{});
    s_->work->run([this, in]() -> workers::done_t {
      auto ids = s_->store->everything(in) | std::views::keys | std::ranges::to<std::set<std::string>>();
      return [this, in, ids = std::move(ids)]() mutable {
        if (const auto since = kept_while_reading_.find(in); since != kept_while_reading_.end()) {
          for (const std::string& id : since->second)
            ids.erase(id);
          kept_while_reading_.erase(since);
        }
        on_disk_[in].insert(ids.begin(), ids.end());
      };
    });
  }
  // A message kept while its chat's ids are being read.
  void noting(const mux::conversation_id& in, const std::string& id) {
    if (const auto reading = kept_while_reading_.find(in); reading != kept_while_reading_.end())
      reading->second.insert(id);
  }

  services* s_;
  std::set<mux::conversation_id> reads_restored_;
  // The gaps of each chat's history on disk, as read and as changed; the
  // message each chat was paged back from, on the server, while it is; and
  // the token of a first sync, for the first message it brings.
  std::map<mux::conversation_id, message_store::gaps_t> gaps_;
  std::set<mux::conversation_id> gaps_kept_before_;
  std::map<mux::conversation_id, std::string> paging_from_;
  // The token each chat last paged back from that brought nothing older.
  std::map<mux::conversation_id, std::string> fruitless_;
  // The token each chat is being paged back from.
  std::map<mux::conversation_id, std::string> asked_token_;
  std::map<mux::conversation_id, std::optional<std::string>> sync_gap_;
  // The ids of each chat's messages on disk, read once when a window is
  // loaded in it: a window over what is there leaves no gap.
  std::map<mux::conversation_id, std::set<std::string>> on_disk_;
  // The chats whose ids are being read, and what was kept in each meanwhile.
  std::map<mux::conversation_id, std::set<std::string>> kept_while_reading_;
};

}  // namespace mux::app
