#include <dpp/dpp.h>

#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <signal.h>

extern char** environ;

namespace {

constexpr std::size_t max_queue_size = 50;
constexpr std::size_t audio_frame_bytes = 3840;

std::string trim(std::string value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

void load_dotenv() {
  std::ifstream file(".env");
  std::string line;

  while (std::getline(file, line)) {
    line = trim(std::move(line));
    if (line.empty() || line.front() == '#') continue;

    const auto separator = line.find('=');
    if (separator == std::string::npos) continue;

    const auto key = trim(line.substr(0, separator));
    auto value = trim(line.substr(separator + 1));
    if (key.empty() || std::getenv(key.c_str())) continue;

    if (value.size() >= 2 &&
        ((value.front() == '"' && value.back() == '"') ||
         (value.front() == '\'' && value.back() == '\''))) {
      value = value.substr(1, value.size() - 2);
    }

    setenv(key.c_str(), value.c_str(), 0);
  }
}

std::string escaped_display(std::string text, std::size_t limit = 120) {
  for (char& character : text) {
    if (character == '\n' || character == '\r' || character == '`') character = ' ';
  }
  if (text.size() > limit) text.resize(limit - 3), text += "...";

  std::string escaped;
  escaped.reserve(text.size() + 16);
  for (const char character : text) {
    if (character == '@') escaped += "@\xE2\x80\x8B";
    else escaped += character;
  }
  return escaped;
}

std::string lower(std::string value) {
  for (char& character : value) {
    character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  }
  return value;
}

bool supported_source(const std::string& query) {
  if (query.rfind("https://", 0) != 0) return true;

  const auto authority_start = 8;
  const auto authority_end = query.find_first_of("/?#", authority_start);
  auto authority = query.substr(
      authority_start,
      authority_end == std::string::npos ? std::string::npos : authority_end - authority_start);
  if (authority.find('@') != std::string::npos) return false;

  const auto port = authority.find(':');
  if (port != std::string::npos) authority.resize(port);
  authority = lower(std::move(authority));

  constexpr std::array<const char*, 5> allowed_domains = {
      "youtube.com", "youtu.be", "soundcloud.com", "vimeo.com", "music.apple.com"};

  for (const char* domain : allowed_domains) {
    const std::string allowed(domain);
    if (authority == allowed ||
        (authority.size() > allowed.size() &&
         authority.compare(authority.size() - allowed.size(), allowed.size(), allowed) == 0 &&
         authority[authority.size() - allowed.size() - 1] == '.')) {
      return true;
    }
  }
  return false;
}

std::string extractor_query(const std::string& query) {
  if (query.rfind("https://", 0) == 0) return query;
  return "ytsearch1:" + query;
}

struct GuildState {
  std::mutex mutex;
  std::condition_variable changed;
  std::deque<std::string> tracks;
  std::string current_track;
  dpp::snowflake text_channel;
  dpp::snowflake voice_channel;
  dpp::discord_client* shard = nullptr;
  dpp::discord_voice_client* voice_client = nullptr;
  pid_t active_process = -1;
  bool voice_ready = false;
  bool paused = false;
  bool skip_current = false;
  bool disconnect_when_idle = false;
  bool shutting_down = false;
};

struct ChildResult {
  int exit_code = -1;
  bool cancelled = false;
  std::string output;
  std::string error;
};

bool is_cancelled(GuildState& state) {
  std::lock_guard lock(state.mutex);
  return state.skip_current || state.disconnect_when_idle || state.shutting_down;
}

void set_active_process(GuildState& state, pid_t pid) {
  bool cancel = false;
  {
    std::lock_guard lock(state.mutex);
    state.active_process = pid;
    cancel = state.skip_current || state.disconnect_when_idle || state.shutting_down;
  }
  if (cancel) kill(pid, SIGTERM);
}

void clear_active_process(GuildState& state, pid_t pid) {
  std::lock_guard lock(state.mutex);
  if (state.active_process == pid) state.active_process = -1;
}

void stop_active_process(GuildState& state) {
  pid_t process = -1;
  {
    std::lock_guard lock(state.mutex);
    process = state.active_process;
  }
  if (process > 0) kill(process, SIGTERM);
}

bool spawn_with_stdout(const std::vector<std::string>& arguments, pid_t& process, int& output_fd,
                       std::string& error) {
  int output_pipe[2];
  if (pipe(output_pipe) != 0) {
    error = std::string("pipe failed: ") + std::strerror(errno);
    return false;
  }

  posix_spawn_file_actions_t actions;
  int result = posix_spawn_file_actions_init(&actions);
  if (result == 0) result = posix_spawn_file_actions_adddup2(&actions, output_pipe[1], STDOUT_FILENO);
  if (result == 0) result = posix_spawn_file_actions_addclose(&actions, output_pipe[0]);
  if (result == 0) result = posix_spawn_file_actions_addclose(&actions, output_pipe[1]);

  if (result != 0) {
    posix_spawn_file_actions_destroy(&actions);
    close(output_pipe[0]);
    close(output_pipe[1]);
    error = std::string("process setup failed: ") + std::strerror(result);
    return false;
  }

  std::vector<char*> argv;
  argv.reserve(arguments.size() + 1);
  for (const auto& argument : arguments) {
    argv.push_back(const_cast<char*>(argument.c_str()));
  }
  argv.push_back(nullptr);

  result = posix_spawnp(&process, argv.front(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(output_pipe[1]);

  if (result != 0) {
    close(output_pipe[0]);
    error = std::string("could not start ") + arguments.front() + ": " + std::strerror(result);
    return false;
  }

  output_fd = output_pipe[0];
  return true;
}

ChildResult capture_process(const std::vector<std::string>& arguments, GuildState& state,
                            std::size_t output_limit) {
  ChildResult result;
  int output_fd = -1;
  pid_t process = -1;
  if (!spawn_with_stdout(arguments, process, output_fd, result.error)) return result;

  set_active_process(state, process);
  bool terminate_sent = false;
  auto terminate_time = std::chrono::steady_clock::time_point{};
  std::array<char, 4096> buffer{};

  while (true) {
    if (is_cancelled(state)) {
      result.cancelled = true;
      if (!terminate_sent) {
        kill(process, SIGTERM);
        terminate_sent = true;
        terminate_time = std::chrono::steady_clock::now();
      } else if (std::chrono::steady_clock::now() - terminate_time > std::chrono::seconds(2)) {
        kill(process, SIGKILL);
      }
    }

    pollfd descriptor{output_fd, POLLIN | POLLHUP, 0};
    const int ready = poll(&descriptor, 1, 200);
    if (ready < 0 && errno == EINTR) continue;
    if (ready < 0) {
      result.error = std::string("poll failed: ") + std::strerror(errno);
      kill(process, SIGTERM);
      break;
    }
    if (ready == 0) continue;

    const auto bytes = read(output_fd, buffer.data(), buffer.size());
    if (bytes == 0) break;
    if (bytes < 0) {
      if (errno == EINTR) continue;
      result.error = std::string("read failed: ") + std::strerror(errno);
      kill(process, SIGTERM);
      break;
    }

    result.output.append(buffer.data(), static_cast<std::size_t>(bytes));
    if (result.output.size() > output_limit) {
      result.error = "extractor output exceeded the allowed size";
      kill(process, SIGTERM);
      break;
    }
  }

  close(output_fd);
  int status = 0;
  while (waitpid(process, &status, 0) < 0 && errno == EINTR) {}
  clear_active_process(state, process);
  if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status)) result.exit_code = 128 + WTERMSIG(status);
  return result;
}

bool wait_until_unpaused(GuildState& state) {
  std::unique_lock lock(state.mutex);
  state.changed.wait(lock, [&] {
    return !state.paused || state.skip_current || state.disconnect_when_idle || state.shutting_down;
  });
  return !state.skip_current && !state.disconnect_when_idle && !state.shutting_down;
}

ChildResult stream_process(const std::vector<std::string>& arguments, GuildState& state,
                          dpp::discord_voice_client* voice_client) {
  ChildResult result;
  int output_fd = -1;
  pid_t process = -1;
  if (!spawn_with_stdout(arguments, process, output_fd, result.error)) return result;

  set_active_process(state, process);
  bool terminate_sent = false;
  auto terminate_time = std::chrono::steady_clock::time_point{};
  std::array<std::uint16_t, audio_frame_bytes / sizeof(std::uint16_t)> frame{};
  std::size_t frame_bytes = 0;
  bool eof = false;

  while (!eof || frame_bytes > 0) {
    if (is_cancelled(state)) {
      result.cancelled = true;
      if (!terminate_sent) {
        kill(process, SIGTERM);
        terminate_sent = true;
        terminate_time = std::chrono::steady_clock::now();
      } else if (std::chrono::steady_clock::now() - terminate_time > std::chrono::seconds(2)) {
        kill(process, SIGKILL);
      }
    }

    if (result.cancelled) break;
    if (!wait_until_unpaused(state)) continue;

    if (!eof && frame_bytes < audio_frame_bytes) {
      pollfd descriptor{output_fd, POLLIN | POLLHUP, 0};
      const int ready = poll(&descriptor, 1, 200);
      if (ready < 0 && errno == EINTR) continue;
      if (ready < 0) {
        result.error = std::string("audio stream poll failed: ") + std::strerror(errno);
        kill(process, SIGTERM);
        break;
      }
      if (ready > 0) {
        auto* destination = reinterpret_cast<char*>(frame.data()) + frame_bytes;
        const auto bytes = read(output_fd, destination, audio_frame_bytes - frame_bytes);
        if (bytes == 0) eof = true;
        else if (bytes < 0) {
          if (errno == EINTR) continue;
          result.error = std::string("audio stream read failed: ") + std::strerror(errno);
          kill(process, SIGTERM);
          break;
        } else {
          frame_bytes += static_cast<std::size_t>(bytes);
        }
      }
    }

    if (frame_bytes == audio_frame_bytes || (eof && frame_bytes > 0)) {
      frame_bytes -= frame_bytes % sizeof(std::uint16_t);
      if (frame_bytes >= sizeof(std::uint16_t)) {
        voice_client->send_audio_raw(frame.data(), frame_bytes);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      frame_bytes = 0;
    }
  }

  close(output_fd);
  int status = 0;
  while (waitpid(process, &status, 0) < 0 && errno == EINTR) {}
  clear_active_process(state, process);
  if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
  else if (WIFSIGNALED(status)) result.exit_code = 128 + WTERMSIG(status);
  return result;
}

}  // namespace

class MusicBot {
 public:
  MusicBot(dpp::cluster& bot, dpp::snowflake command_guild)
      : bot_(bot), command_guild_(command_guild) {
    bot_.on_log(dpp::utility::cout_logger());
    bot_.on_ready([this](const dpp::ready_t&) { register_commands(); });
    bot_.on_voice_ready([this](const dpp::voice_ready_t& event) { voice_ready(event); });
    bot_.on_slashcommand([this](const dpp::slashcommand_t& event) { handle_command(event); });
  }

  ~MusicBot() {
    {
      std::lock_guard states_lock(states_mutex_);
      for (auto& [guild_id, state] : states_) {
        (void)guild_id;
        pid_t process = -1;
        {
          std::lock_guard state_lock(state->mutex);
          state->shutting_down = true;
          process = state->active_process;
        }
        state->changed.notify_all();
        if (process > 0) kill(process, SIGTERM);
      }
    }
    for (auto& worker : workers_) {
      if (worker.joinable()) worker.join();
    }
  }

 private:
  dpp::cluster& bot_;
  dpp::snowflake command_guild_;
  std::mutex states_mutex_;
  std::map<dpp::snowflake, std::unique_ptr<GuildState>> states_;
  std::vector<std::thread> workers_;

  GuildState& state_for(dpp::snowflake guild_id) {
    std::lock_guard lock(states_mutex_);
    auto [iterator, inserted] =
        states_.try_emplace(guild_id, std::make_unique<GuildState>());
    if (inserted) {
      GuildState* state = iterator->second.get();
      workers_.emplace_back([this, guild_id, state] { worker_loop(guild_id, *state); });
    }
    return *iterator->second;
  }

  void register_commands() {
    if (!dpp::run_once<struct register_music_bot_commands>()) return;

    auto play = dpp::slashcommand("play", "Play a track or add it to the queue.", bot_.me.id)
                    .add_option(dpp::command_option(
                        dpp::co_string, "query", "A track name or supported media URL", true));

    bot_.guild_bulk_command_create(
        {play,
         dpp::slashcommand("pause", "Pause the current track.", bot_.me.id),
         dpp::slashcommand("resume", "Resume playback.", bot_.me.id),
         dpp::slashcommand("skip", "Skip the current track.", bot_.me.id),
         dpp::slashcommand("stop", "Stop playback and clear the queue.", bot_.me.id),
         dpp::slashcommand("queue", "Show the current track and upcoming queue.", bot_.me.id)},
        command_guild_, dpp::utility::log_error());
  }

  void voice_ready(const dpp::voice_ready_t& event) {
    std::lock_guard states_lock(states_mutex_);
    for (auto& [guild_id, state] : states_) {
      (void)guild_id;
      std::lock_guard state_lock(state->mutex);
      if (state->voice_channel == event.voice_channel_id) {
        state->voice_client = event.voice_client;
        state->voice_ready = event.voice_client && event.voice_client->is_ready();
        state->changed.notify_all();
      }
    }
  }

  void handle_command(const dpp::slashcommand_t& event) {
    const auto name = event.command.get_command_name();
    const auto guild_id = event.command.guild_id;
    if (guild_id.empty()) {
      reply(event, "This command can only be used in a server.", true);
      return;
    }

    if (name == "play") {
      play(event, guild_id);
      return;
    }

    GuildState* state = find_state(guild_id);
    if (!state) {
      reply(event, "There is no active queue.", true);
      return;
    }

    if (name == "pause") pause(event, *state);
    else if (name == "resume") resume(event, *state);
    else if (name == "skip") skip(event, *state);
    else if (name == "stop") stop(event, *state);
    else if (name == "queue") show_queue(event, *state);
  }

  GuildState* find_state(dpp::snowflake guild_id) {
    std::lock_guard lock(states_mutex_);
    const auto iterator = states_.find(guild_id);
    return iterator == states_.end() ? nullptr : iterator->second.get();
  }

  void play(const dpp::slashcommand_t& event, dpp::snowflake guild_id) {
    auto query = trim(event.get_parameter("query").str());
    if (query.empty() || query.size() > 500) {
      reply(event, "Enter a track name or a supported HTTPS media URL.", true);
      return;
    }
    if (!supported_source(query)) {
      reply(event, "Use a track name or a supported HTTPS URL (YouTube, SoundCloud, Vimeo, or Apple Music).", true);
      return;
    }

    auto* guild = dpp::find_guild(guild_id);
    if (!guild) {
      reply(event, "I could not find this server in the Discord cache.", true);
      return;
    }

    const auto user_id = event.command.get_issuing_user().id;
    const auto member_voice = guild->voice_members.find(user_id);
    if (member_voice == guild->voice_members.end()) {
      reply(event, "Join a voice channel before using this command.", true);
      return;
    }
    const auto voice_channel = member_voice->second.channel_id;

    auto& state = state_for(guild_id);
    {
      std::lock_guard lock(state.mutex);
      if (state.current_track.size() > 0 && state.voice_channel != voice_channel) {
        reply(event, "Playback is already active in another voice channel.", true);
        return;
      }
    }

    auto* current_voice = event.from()->get_voice(guild_id);
    if (current_voice && current_voice->channel_id != voice_channel) {
      event.from()->disconnect_voice(guild_id);
      current_voice = nullptr;
    }

    {
      std::lock_guard lock(state.mutex);
      state.shard = event.from();
      state.text_channel = event.command.channel_id;
      state.voice_channel = voice_channel;
      if (current_voice && current_voice->voiceclient && current_voice->voiceclient->is_ready()) {
        state.voice_client = current_voice->voiceclient.get();
        state.voice_ready = true;
      } else if (!current_voice) {
        state.voice_client = nullptr;
        state.voice_ready = false;
      }
    }

    if (!current_voice && !guild->connect_member_voice(*event.owner, user_id)) {
      reply(event, "I could not join your voice channel. Check my Connect and Speak permissions.", true);
      return;
    }

    {
      std::lock_guard lock(state.mutex);
      if (state.tracks.size() >= max_queue_size) {
        reply(event, "The queue is full (maximum 50 tracks).", true);
        return;
      }
      state.tracks.push_back(query);
      state.changed.notify_all();
    }
    reply(event, "Added **" + escaped_display(query) + "** to the queue.");
  }

  void pause(const dpp::slashcommand_t& event, GuildState& state) {
    dpp::discord_voice_client* voice = nullptr;
    {
      std::lock_guard lock(state.mutex);
      if (state.current_track.empty()) {
        reply(event, "There is no track playing right now.", true);
        return;
      }
      state.paused = true;
      voice = state.voice_client;
    }
    if (voice) voice->pause_audio(true);
    state.changed.notify_all();
    reply(event, "Playback paused.");
  }

  void resume(const dpp::slashcommand_t& event, GuildState& state) {
    dpp::discord_voice_client* voice = nullptr;
    {
      std::lock_guard lock(state.mutex);
      if (state.current_track.empty()) {
        reply(event, "There is no track to resume.", true);
        return;
      }
      state.paused = false;
      voice = state.voice_client;
    }
    if (voice) voice->pause_audio(false);
    state.changed.notify_all();
    reply(event, "Playback resumed.");
  }

  void skip(const dpp::slashcommand_t& event, GuildState& state) {
    pid_t process = -1;
    {
      std::lock_guard lock(state.mutex);
      if (state.current_track.empty()) {
        if (state.tracks.empty()) {
          reply(event, "There is no track to skip.", true);
          return;
        }
        state.tracks.pop_front();
      } else {
        state.skip_current = true;
        process = state.active_process;
      }
    }
    if (process > 0) kill(process, SIGTERM);
    state.changed.notify_all();
    reply(event, "Skipped the current track.");
  }

  void stop(const dpp::slashcommand_t& event, GuildState& state) {
    pid_t process = -1;
    {
      std::lock_guard lock(state.mutex);
      if (state.current_track.empty() && state.tracks.empty()) {
        reply(event, "There is no active queue.", true);
        return;
      }
      state.tracks.clear();
      state.skip_current = true;
      state.disconnect_when_idle = true;
      process = state.active_process;
    }
    if (process > 0) kill(process, SIGTERM);
    state.changed.notify_all();
    reply(event, "Playback stopped and the queue was cleared.");
  }

  void show_queue(const dpp::slashcommand_t& event, GuildState& state) {
    std::ostringstream response;
    std::lock_guard lock(state.mutex);
    if (state.current_track.empty() && state.tracks.empty()) {
      reply(event, "There is no active queue.", true);
      return;
    }

    response << "**Now playing:** "
             << (state.current_track.empty() ? "Nothing" : escaped_display(state.current_track, 200))
             << "\n\n**Up next:**\n";
    if (state.tracks.empty()) {
      response << "No upcoming tracks.";
    } else {
      const auto count = std::min<std::size_t>(state.tracks.size(), 10);
      for (std::size_t index = 0; index < count; ++index) {
        response << index + 1 << ". " << escaped_display(state.tracks[index]) << '\n';
      }
    }
    reply(event, response.str());
  }

  void worker_loop(dpp::snowflake guild_id, GuildState& state) {
    while (true) {
      std::string query;
      dpp::discord_voice_client* voice = nullptr;
      dpp::snowflake channel;
      dpp::discord_client* shard = nullptr;

      {
        std::unique_lock lock(state.mutex);
        state.changed.wait(lock, [&] {
          return state.shutting_down || state.disconnect_when_idle ||
                 (state.voice_ready && !state.tracks.empty());
        });

        if (state.shutting_down) return;
        if (state.disconnect_when_idle && state.current_track.empty()) {
          state.disconnect_when_idle = false;
          state.skip_current = false;
          state.paused = false;
          state.voice_ready = false;
          state.voice_client = nullptr;
          state.voice_channel = {};
          shard = state.shard;
          lock.unlock();
          if (shard) shard->disconnect_voice(guild_id);
          continue;
        }

        if (!state.voice_ready || state.tracks.empty()) continue;
        query = std::move(state.tracks.front());
        state.tracks.pop_front();
        state.current_track = query;
        state.skip_current = false;
        voice = state.voice_client;
        channel = state.text_channel;
      }

      send_message(channel, "Now playing **" + escaped_display(query) + "**.");
      const auto resolved = resolve_stream(query, state);
      if (is_cancelled(state)) {
        finish_track(state);
        continue;
      }
      if (resolved.exit_code != 0 || resolved.output.empty()) {
        std::cerr << "yt-dlp could not resolve a queued track";
        if (!resolved.error.empty()) std::cerr << ": " << resolved.error;
        std::cerr << '\n';
        send_message(channel, "I couldn't resolve that track. Check the bot logs and try another query.");
        finish_track(state);
        continue;
      }

      if (!voice || !voice->is_ready()) {
        send_message(channel, "Voice playback is not ready; the track was skipped.");
        finish_track(state);
        continue;
      }

      const auto streamed = stream_process(
          {"ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-rw_timeout", "15000000",
           "-i", trim(resolved.output), "-vn", "-f", "s16le", "-acodec", "pcm_s16le",
           "-ar", "48000", "-ac", "2", "pipe:1"},
          state, voice);
      if (!streamed.cancelled && streamed.exit_code != 0) {
        std::cerr << "ffmpeg failed while playing a track";
        if (!streamed.error.empty()) std::cerr << ": " << streamed.error;
        std::cerr << '\n';
        send_message(channel, "Audio playback failed. Check the bot logs and try another track.");
      }
      finish_track(state);
    }
  }

  ChildResult resolve_stream(const std::string& query, GuildState& state) {
    return capture_process(
        {"yt-dlp", "--quiet", "--no-warnings", "--no-playlist", "--no-progress",
         "--format", "bestaudio", "--get-url", "--socket-timeout", "15",
         "--retries", "1", "--extractor-retries", "1", "--", extractor_query(query)},
        state, 16384);
  }

  void finish_track(GuildState& state) {
    std::lock_guard lock(state.mutex);
    state.current_track.clear();
    state.skip_current = false;
    state.paused = false;
    state.changed.notify_all();
  }

  void send_message(dpp::snowflake channel, const std::string& content) {
    if (channel.empty()) return;
    bot_.message_create(dpp::message(channel, content), dpp::utility::log_error());
  }

  static void reply(const dpp::slashcommand_t& event, const std::string& content,
                    bool ephemeral = false) {
    dpp::message response(content);
    if (ephemeral) response.set_flags(dpp::m_ephemeral);
    event.reply(response);
  }
};

int main() {
  load_dotenv();

  const char* token = std::getenv("DISCORD_TOKEN");
  const char* guild_id_text = std::getenv("DISCORD_GUILD_ID");
  if (!token || std::string(token).empty() || !guild_id_text || std::string(guild_id_text).empty()) {
    std::cerr << "Set DISCORD_TOKEN and DISCORD_GUILD_ID in .env or the process environment.\n";
    return 1;
  }

  dpp::snowflake guild_id;
  try {
    std::size_t parsed = 0;
    const auto value = std::stoull(guild_id_text, &parsed);
    if (parsed != std::strlen(guild_id_text) || value == 0) {
      throw std::invalid_argument("invalid server ID");
    }
    guild_id = dpp::snowflake(value);
  } catch (const std::exception&) {
    std::cerr << "DISCORD_GUILD_ID must be a valid numeric Discord server ID.\n";
    return 1;
  }

  dpp::cluster bot(token, dpp::i_guilds | dpp::i_guild_voice_states);
  MusicBot music_bot(bot, guild_id);
  bot.start(dpp::st_wait);
  return 0;
}
