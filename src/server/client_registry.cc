#include "server/client_registry.h"

#include <chrono>
#include <string_view>
#include <utility>

namespace larderkv {

int64_t ClientClockMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

namespace {

void AssignIfChanged(std::string& dst, std::string_view src) {
  if (dst != src) dst.assign(src);
}

}  // namespace

// Redis catClientInfoString's letters, in its order, for what a Session tracks: x MULTI, b blocked,
// r READONLY; N when none applies.
void ApplySession(const Session& s, ClientRecord* r) {
  char flags[4];
  size_t n = 0;
  if (s.multi.active) flags[n++] = 'x';
  if (s.blocked != nullptr || s.postponed.has_value()) flags[n++] = 'b';  // blockPostponeClient: blocked
  if (s.readonly_reads) flags[n++] = 'r';
  if (n == 0) flags[n++] = 'N';
  AssignIfChanged(r->flags, std::string_view(flags, n));
  AssignIfChanged(r->name, s.name);
  AssignIfChanged(r->lib_name, s.lib_name);
  AssignIfChanged(r->lib_ver, s.lib_ver);
  r->last_cmd = s.last_cmd;
  r->db = s.db;
  r->multi = s.multi.active ? static_cast<int>(s.multi.queued.size()) : -1;
  r->resp = s.protocol;
}

std::string FormatClientLine(const ClientRecord& r, int64_t now_ms) {
  const auto num = [](auto v) { return std::to_string(v); };
  std::string o;
  o.reserve(320);
  o.append("id=").append(num(r.id));
  o.append(" addr=").append(r.addr);
  o.append(" laddr=").append(r.laddr);
  o.append(" fd=").append(num(r.fd));
  o.append(" name=").append(r.name);
  o.append(" age=").append(num((now_ms - r.created_ms) / 1000));
  o.append(" idle=").append(num((now_ms - r.last_ms) / 1000));
  o.append(" flags=").append(r.flags);
  o.append(" db=").append(num(r.db));
  o.append(" sub=0 psub=0 ssub=0");
  o.append(" multi=").append(num(r.multi));
  o.append(" qbuf=").append(num(r.qbuf));
  o.append(" qbuf-free=").append(num(r.qbuf_free));
  o.append(" argv-mem=0 multi-mem=0 rbs=0 rbp=0");
  o.append(" obl=").append(num(r.obl));
  o.append(" oll=").append(num(r.oll));
  o.append(" omem=").append(num(r.omem));
  o.append(" tot-mem=").append(num(r.tot_mem));
  o.append(" events=r");
  o.append(" cmd=").append(r.last_cmd.empty() ? std::string_view("NULL") : r.last_cmd);
  o.append(" user=default redir=-1");
  o.append(" resp=").append(num(r.resp));
  o.append(" lib-name=").append(r.lib_name);
  o.append(" lib-ver=").append(r.lib_ver);
  return o;
}

ClientRegistry::Handle& ClientRegistry::Handle::operator=(Handle&& o) noexcept {
  if (this != &o) {
    Reset();
    state_ = std::move(o.state_);
    entry_ = std::move(o.entry_);
  }
  return *this;
}

void ClientRegistry::Handle::Update(const ClientRecord& r) {
  if (entry_ == nullptr) return;
  std::lock_guard lock(entry_->mu);
  ClientRecord& d = entry_->rec;
  d.name = r.name;
  d.lib_name = r.lib_name;
  d.lib_ver = r.lib_ver;
  d.last_ms = r.last_ms;
  d.flags = r.flags;
  d.db = r.db;
  d.multi = r.multi;
  d.qbuf = r.qbuf;
  d.qbuf_free = r.qbuf_free;
  d.obl = r.obl;
  d.oll = r.oll;
  d.omem = r.omem;
  d.tot_mem = r.tot_mem;
  d.last_cmd = r.last_cmd;
  d.resp = r.resp;
}

void ClientRegistry::Handle::Reset() {
  if (entry_ == nullptr) return;
  {
    std::lock_guard lock(state_->mu);
    const auto it = state_->entries.find(entry_->id);
    if (it != state_->entries.end() && it->second == entry_) state_->entries.erase(it);
  }
  entry_.reset();
  state_.reset();
}

ClientRegistry::Handle ClientRegistry::Add(ClientRecord initial) {
  auto entry = std::make_shared<Entry>(initial.id);
  entry->rec = std::move(initial);
  {
    std::lock_guard lock(state_->mu);
    state_->entries[entry->id] = entry;
  }
  return Handle(state_, std::move(entry));
}

std::vector<ClientRecord> ClientRegistry::Snapshot(
    const std::function<bool(const ClientRecord&)>& keep) const {
  std::vector<std::shared_ptr<Entry>> entries;
  {
    std::lock_guard lock(state_->mu);
    entries.reserve(state_->entries.size());
    for (const auto& [id, e] : state_->entries) entries.push_back(e);
  }
  std::vector<ClientRecord> out;
  out.reserve(entries.size());
  for (const auto& e : entries) {
    {
      std::lock_guard lock(e->mu);
      out.push_back(e->rec);
    }
    if (!keep(out.back())) out.pop_back();
  }
  return out;
}

std::optional<ClientRecord> ClientRegistry::Get(uint64_t id) const {
  std::shared_ptr<Entry> e;
  {
    std::lock_guard lock(state_->mu);
    const auto it = state_->entries.find(id);
    if (it == state_->entries.end()) return std::nullopt;
    e = it->second;
  }
  std::lock_guard lock(e->mu);
  return e->rec;
}

size_t ClientRegistry::size() const {
  std::lock_guard lock(state_->mu);
  return state_->entries.size();
}

}  // namespace larderkv
