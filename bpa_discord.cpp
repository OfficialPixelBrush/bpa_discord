/*
 * Copyright (c) 2025-2026, Pixel Brush <pixelbrush.dev>
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

/**
 * Discord bridge for Betrock++, packaged as a standalone addon.
 *
 * Features:
 *   - Minecraft chat  -> Discord (via webhook with the player's name + skin face, or as the bot)
 *   - Discord chat    -> Minecraft (messages in the configured channels)
 *   - Several channels, webhooks and bots (also on different Discord servers), listed in
 *     "bpa_discord_channels.json". Players choose where their chat goes with /discord select
 *     and see the channels with /discord list.
 *   - A prefix/postfix (max 4 characters each) around Discord users' names in-game, globally and
 *     per channel
 *   - "[user] reacted with :emoji:" notices for Discord reactions (can be turned off)
 *   - Join/leave embeds (with the current player count), server start/stop notices
 *   - Optional: live player count in the channel topic, and "Server offline" on shutdown
 *   - Slash commands: /status, /list, /tps, /version, and (opt-in) /execute
 *   - Crash reports: the crash log is posted to the channel as a file attachment
 *
 * All settings live in "bpa_discord.json" in the server's working directory (a template is
 * generated on first load). Settings from older versions (bpa_discord.properties, discord-*
 * keys in server.properties) are converted into it automatically and then removed from the old
 * files.
 *
 * Requires D++ (dpp). The bot needs the Message Content Intent in the Developer Portal.
 */

#include "addon_api.h"

#include <dpp/dpp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <functional>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

constexpr const char* ADDON_ID = "bpa_discord";
constexpr const char* ADDON_NAME = "Discord Bridge";
constexpr const char* ADDON_VERSION = "0.7.1";
constexpr const char* CONFIG_FILE = "bpa_discord.properties";
constexpr const char* CHANNELS_FILE = "bpa_discord_channels.json"; // short-lived interim format, only migrated
constexpr const char* SETTINGS_FILE = "bpa_discord.json";
constexpr const char* SERVER_CONFIG_FILE = "server.properties";

// Players are only sent Discord chat once they've been registered for this many server
// ticks. The join event fires *before* the Login packet is sent, and a chat packet that
// arrives ahead of Login can confuse the client.
constexpr uint64_t CHAT_READY_TICKS = 40;

// Discord rate-limits channel edits harshly (roughly 2 per 10 minutes per channel), so the
// topic is only refreshed this often; changes in between are coalesced into one update.
constexpr std::chrono::minutes TOPIC_MIN_INTERVAL{ 5 };

// How long shutdown waits for the "Server offline" topic edit before giving up.
constexpr std::chrono::milliseconds TOPIC_SHUTDOWN_WAIT{ 3000 };

// How long the crash handler waits for the crash report to reach Discord before letting the
// server finish dying.
constexpr std::chrono::milliseconds CRASH_REPORT_WAIT{ 8000 };

// Discord rejects uploads over its size limit; crash logs beyond this are cut (head kept).
constexpr size_t CRASH_LOG_MAX_BYTES = 8 * 1024 * 1024;

// Server stats (TPS/MSPT) are re-read from the host every this many ticks.
constexpr uint64_t STATS_REFRESH_TICKS = 20;

// Skin face URLs get a "?v=" bucket that changes at most this often. A changed skin then
// shows up in Discord within this window, while repeat messages inside it reuse Discord's
// cached image instead of hammering the image host.
constexpr long long SKIN_REFRESH_SECONDS = 60 * 60; // 1 hour

// /execute input limit.
constexpr size_t EXECUTE_MAX_LENGTH = 256;

// Prefix/postfix around a Discord user's name in-game: at most this many visible characters
// (colour codes are free) and this many bytes in total.
constexpr size_t AFFIX_MAX_CHARS = 4;
constexpr size_t AFFIX_MAX_BYTES = 32;
constexpr const char* DEFAULT_PREFIX = "[";
constexpr const char* DEFAULT_POSTFIX = "]";

// Longest channel label kept (players type these in /discord select).
constexpr size_t LABEL_MAX_BYTES = 32;

constexpr const char* DEFAULT_TOPIC_ONLINE = "Online | Players: {count}";
constexpr const char* DEFAULT_TOPIC_OFFLINE = "Offline";

enum class Level { Info, Warn, Error };

enum class ReceiveMode {
	All,      // players hear every bridged channel
	Selected, // players only hear the channel they currently talk through
};

struct Config {
	std::string token;   // default bot token, for channels that don't have their own bot_token
	std::string guildId; // default guild for slash commands

	// Global defaults for how Discord users are shown in-game: prefix + name + postfix.
	// Stored sanitised, so they may contain "§x" colour codes. Every channel can override them.
	std::string prefix = DEFAULT_PREFIX;
	std::string postfix = DEFAULT_POSTFIX;
	// "[name] reacted with :emoji:" notices for Discord reactions. Channels can override this.
	bool reactions = true;
	// Turn "@username" in player chat into a real Discord ping when that user exists in the
	// channel's server. Off by default. Channels can override this.
	bool mentions = false;
	ReceiveMode receive = ReceiveMode::All;

	// Channel topic status. Off by default: it overwrites the channel's existing topic and
	// needs the bot to have the Manage Channels permission. Channels can override this.
	bool topicEnabled = false;
	std::string topicOnline = DEFAULT_TOPIC_ONLINE; // {count} = players online
	std::string topicOffline = DEFAULT_TOPIC_OFFLINE;

	// Post the crash log to the channels when the server crashes.
	bool crashReports = true;

	// /execute is only registered when at least one role or user is allowed to use it.
	std::vector<dpp::snowflake> executeRoles;
	std::vector<dpp::snowflake> executeUsers;

	bool ExecuteEnabled() const { return !executeRoles.empty() || !executeUsers.empty(); }
};

// One entry of bpa_discord_channels.json as written, before validation. An unset optional
// means "use the global setting".
struct LinkSpec {
	std::string label;
	std::string channelId;
	std::string webhookUrl;
	std::string botToken;
	std::string guildId;
	std::optional<std::string> prefix;
	std::optional<std::string> postfix;
	std::optional<bool> reactions;
	std::optional<bool> mentions;
	std::optional<bool> topicStatus;
};

struct Session;

// Result of looking up an "@name" in a server's member list. id 0 = no such user (or the lookup failed).
struct MentionCacheEntry {
	uint64_t id = 0;
	std::chrono::steady_clock::time_point expires{};
};

// One bridged Discord channel (with its optional webhook and its resolved settings).
struct Link {
	std::string label;       // what players type in /discord select
	dpp::snowflake channel;
	std::string channelText; // the channel id as text, for /discord select id
	std::string guildId;     // empty = slash commands are registered globally
	dpp::webhook webhook;    // base webhook; name/avatar are set on a copy per message
	bool hasWebhook = false;

	std::string prefix;      // resolved (per-channel or global), already sanitised
	std::string postfix;
	bool reactions = true;
	bool mentions = false;   // resolved: "@name" in player chat pings that Discord user
	bool topicEnabled = false;

	Session* session = nullptr; // the bot that serves this channel

	// @mention lookups. The guild is only needed when guild_id isn't configured; it is read from the
	// channel once. The cache is touched by the server thread and by D++ callbacks.
	std::atomic<uint64_t> resolvedGuild{ 0 };
	std::mutex mentionMutex;
	std::map<std::string, MentionCacheEntry> mentionCache; // key: lower-case name

	// Channel topic bookkeeping.
	bool topicEverSent = false; // server thread only
	std::chrono::steady_clock::time_point lastTopicSend{};
	std::atomic<bool> topicDirty{ false };    // server thread and D++ callbacks
	std::atomic<bool> topicInFlight{ false }; // server thread and D++ callbacks
};

// One Discord bot connection. Channels that share a bot token share a session.
struct Session {
	std::string token;
	std::unique_ptr<dpp::cluster> cluster;
	std::vector<Link*> links;
	// Guilds slash commands are registered to. Empty = register globally.
	std::vector<std::string> guildIds;
	std::atomic<bool> commandsRegistered{ false };
};

struct InboundMessage {
	enum class Kind { Chat, Reaction };
	Kind kind = Kind::Chat;
	Link* link = nullptr;
	std::string author;
	std::string content; // the chat text, or the emoji label for a reaction
};

struct PlayerEntry {
	bp_player* player;
	std::string name;
	uint64_t joinTick;
	Link* link; // the channel this player's chat is sent to
};

// An /execute invocation waiting for the server thread (host API calls are server-thread only).
struct PendingCommand {
	dpp::slashcommand_t event;
	std::string command;
	std::string user;
};

struct Bot {
	Config config;
	std::vector<std::unique_ptr<Session>> sessions;
	std::vector<std::unique_ptr<Link>> links; // never changes after start; the first is the default

	std::mutex mutex; // guards everything below
	std::queue<InboundMessage> inbound;
	std::vector<PlayerEntry> players;
	std::queue<std::pair<Level, std::string>> logs;
	std::queue<PendingCommand> commands;

	std::atomic<bool> running{ false };

	// Cached host stats. Written on the server thread, read by slash-command handlers.
	std::string serverVersion; // set once before the bots start
	std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now();
	std::atomic<double> tps{ -1.0 }; // < 0 = not sampled yet
	std::atomic<double> mspt{ -1.0 };

	// Server thread only.
	uint64_t tick = 0;
	bool startNoticeSent = false;
	bool crashReported = false;
};

const bp_api* g_api = nullptr;
std::unique_ptr<Bot> g_bot;

// ---------------------------------------------------------------------------------
// Logging. The host logger is only safe to use from the server thread, so anything
// that runs on a D++ thread goes through a queue that is flushed on server ticks.
// ---------------------------------------------------------------------------------

void LogNow(Level _level, const std::string& _msg) {
	if (!g_api)
		return;
	switch (_level) {
	case Level::Info:
		g_api->log.info(g_api, _msg.c_str());
		break;
	case Level::Warn:
		g_api->log.warning(g_api, _msg.c_str());
		break;
	case Level::Error:
		g_api->log.error(g_api, _msg.c_str());
		break;
	}
}

void LogAsync(Bot& _bot, Level _level, std::string _msg) {
	std::lock_guard lock(_bot.mutex);
	_bot.logs.emplace(_level, std::move(_msg));
}

void FlushLogs(Bot& _bot) {
	std::queue<std::pair<Level, std::string>> pending;
	{
		std::lock_guard lock(_bot.mutex);
		pending.swap(_bot.logs);
	}
	while (!pending.empty()) {
		LogNow(pending.front().first, pending.front().second);
		pending.pop();
	}
}

// ---------------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------------

void ReplaceAll(std::string& _haystack, const std::string& _from, const std::string& _to) {
	if (_from.empty())
		return;
	size_t pos = 0;
	while ((pos = _haystack.find(_from, pos)) != std::string::npos) {
		_haystack.replace(pos, _from.size(), _to);
		pos += _to.size();
	}
}

std::string Trim(const std::string& _s) {
	size_t b = 0, e = _s.size();
	while (b < e && std::isspace(static_cast<unsigned char>(_s[b])))
		++b;
	while (e > b && std::isspace(static_cast<unsigned char>(_s[e - 1])))
		--e;
	return _s.substr(b, e - b);
}

bool ParseBool(const std::string& _value, bool _default) {
	std::string v = Trim(_value);
	std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (v == "true" || v == "1" || v == "yes" || v == "on")
		return true;
	if (v == "false" || v == "0" || v == "no" || v == "off")
		return false;
	return _default;
}

std::string FormatTopic(const std::string& _template, size_t _count) {
	std::string topic = _template;
	ReplaceAll(topic, "{count}", std::to_string(_count));
	return topic;
}

// Escapes Discord markdown so names like "my_cool_name" don't render as italics.
std::string EscapeMarkdown(const std::string& _input) {
	std::string out;
	out.reserve(_input.size());
	for (const char c : _input) {
		if (c == '\\' || c == '_' || c == '*' || c == '~' || c == '`' || c == '|' || c == '>')
			out += '\\';
		out += c;
	}
	return out;
}

std::string FormatDuration(std::chrono::seconds _total) {
	const long long secs = _total.count();
	const long long d = secs / 86400, h = (secs % 86400) / 3600, m = (secs % 3600) / 60;
	if (d > 0)
		return std::format("{}d {}h {}m", d, h, m);
	if (h > 0)
		return std::format("{}h {}m", h, m);
	return std::format("{}m {}s", m, secs % 60);
}

// Splits "123, 456;789" into snowflakes; invalid entries are skipped.
std::vector<dpp::snowflake> ParseSnowflakeList(const std::string& _value) {
	std::vector<dpp::snowflake> out;
	std::string token;
	auto flush = [&] {
		if (!token.empty()) {
			if (dpp::snowflake id{ token }; id != 0)
				out.push_back(id);
			token.clear();
		}
	};
	for (const char c : _value) {
		if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c)))
			flush();
		else
			token += c;
	}
	flush();
	return out;
}

std::string RemoveMinecraftFormatting(const std::string& _input) {
	std::string result;
	result.reserve(_input.size());

	for (size_t i = 0; i < _input.size(); ++i) {
		// UTF-8 encoding of § is C2 A7, followed by one format code character
		if (static_cast<unsigned char>(_input[i]) == 0xC2 && i + 1 < _input.size() &&
		    static_cast<unsigned char>(_input[i + 1]) == 0xA7) {
			i += 1;
			if (i + 1 < _input.size())
				i += 1;
			continue;
		}
		result += _input[i];
	}

	return result;
}

// Cuts to at most _maxBytes without splitting a UTF-8 sequence.
std::string TruncateUtf8(const std::string& _s, size_t _maxBytes) {
	if (_s.size() <= _maxBytes)
		return _s;
	size_t end = _maxBytes;
	while (end > 0 && (static_cast<unsigned char>(_s[end]) & 0xC0) == 0x80)
		--end;
	return _s.substr(0, end);
}

std::string ToLower(std::string _s) {
	std::transform(_s.begin(), _s.end(), _s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return _s;
}

bool EqualsIgnoreCase(const std::string& _a, const std::string& _b) {
	return ToLower(_a) == ToLower(_b);
}

// Digits only; anything else (or 0) gives an empty snowflake instead of relying on how D++
// handles garbage input.
dpp::snowflake ParseSnowflake(const std::string& _text) {
	if (_text.empty() || _text.size() > 20 ||
	    !std::all_of(_text.begin(), _text.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
		return dpp::snowflake{};
	return dpp::snowflake{ _text };
}

// Cleans a configured prefix/postfix: "&x" colour codes become "§x", control characters are
// dropped, and the result is cut to AFFIX_MAX_CHARS visible characters (colour codes are free,
// but the whole thing is still capped at AFFIX_MAX_BYTES). Sets *_truncated when text was cut.
std::string SanitizeAffix(const std::string& _input, bool* _truncated = nullptr) {
	const auto isColorCode = [](char c) {
		const char l = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return (l >= '0' && l <= '9') || (l >= 'a' && l <= 'f') || (l >= 'k' && l <= 'o') || l == 'r';
	};

	std::string out;
	size_t visible = 0;
	bool cut = false;

	for (size_t i = 0; i < _input.size();) {
		const unsigned char c = static_cast<unsigned char>(_input[i]);

		// "&x", or a literal "§x" (UTF-8: C2 A7 followed by the code character)
		size_t codeLen = 0;
		if (c == '&' && i + 1 < _input.size() && isColorCode(_input[i + 1]))
			codeLen = 2;
		else if (c == 0xC2 && i + 2 < _input.size() && static_cast<unsigned char>(_input[i + 1]) == 0xA7 &&
		         isColorCode(_input[i + 2]))
			codeLen = 3;

		if (codeLen != 0) {
			std::string code = "\xC2\xA7";
			code += static_cast<char>(std::tolower(static_cast<unsigned char>(_input[i + codeLen - 1])));
			if (out.size() + code.size() > AFFIX_MAX_BYTES) {
				cut = true;
				break;
			}
			out += code;
			i += codeLen;
			continue;
		}

		// One UTF-8 character.
		size_t len = 1;
		if (c >= 0xF0)
			len = 4;
		else if (c >= 0xE0)
			len = 3;
		else if (c >= 0xC0)
			len = 2;
		if (i + len > _input.size())
			len = _input.size() - i;

		if (c < 0x20 || c == 0x7F) {
			i += len;
			continue;
		}
		if (visible >= AFFIX_MAX_CHARS || out.size() + len > AFFIX_MAX_BYTES) {
			cut = true;
			break;
		}
		out.append(_input, i, len);
		++visible;
		i += len;
	}

	if (_truncated)
		*_truncated = cut;
	return out;
}

// Builds "§9<prefix>name<postfix> §f…" lines, each at most 119 bytes (tag included).
// The prefix/postfix are already sanitised and may carry their own colour codes.
std::vector<std::string> FormatDiscordChatLines(const std::string& _author, const std::string& _content,
                                                const std::string& _prefix, const std::string& _postfix) {
	static constexpr size_t MAX_LINE = 119;

	std::string author = RemoveMinecraftFormatting(_author);
	std::string content = RemoveMinecraftFormatting(_content);
	for (char& c : content) {
		if (c == '\n' || c == '\r' || c == '\t')
			c = ' ';
	}

	auto makePrefix = [&](const std::string& name) {
		return "§9" + _prefix + name + _postfix + " §f";
	};

	std::string prefix = makePrefix(author);
	if (prefix.size() >= MAX_LINE) {
		const size_t overhead = makePrefix("").size();
		const size_t maxName = overhead < MAX_LINE ? MAX_LINE - overhead : 0;
		if (author.size() > maxName)
			author = TruncateUtf8(author, maxName);
		prefix = makePrefix(author);
	}

	const size_t contentBudget = MAX_LINE > prefix.size() ? MAX_LINE - prefix.size() : 0;
	std::vector<std::string> lines;

	if (contentBudget == 0) {
		lines.push_back(prefix.substr(0, MAX_LINE));
		return lines;
	}

	if (content.empty()) {
		lines.push_back(prefix);
		return lines;
	}

	size_t offset = 0;
	while (offset < content.size()) {
		size_t end = std::min(offset + contentBudget, content.size());
		// Don't split a multi-byte UTF-8 sequence across two lines.
		if (end < content.size()) {
			size_t safe = end;
			while (safe > offset && (static_cast<unsigned char>(content[safe]) & 0xC0) == 0x80)
				--safe;
			if (safe > offset)
				end = safe;
		}
		lines.push_back(prefix + content.substr(offset, end - offset));
		offset = end;
	}

	return lines;
}

// "<prefix>name<postfix> reacted with :emoji:" as one grey line of at most 119 bytes.
std::string FormatReactionLine(const std::string& _author, const std::string& _label, const std::string& _prefix,
                               const std::string& _postfix) {
	static constexpr size_t MAX_LINE = 119;

	const std::string head = "§7" + _prefix;
	const std::string tail = _postfix + " reacted with " + RemoveMinecraftFormatting(_label);
	const size_t fixed = head.size() + tail.size();
	const size_t nameBudget = fixed < MAX_LINE ? MAX_LINE - fixed : 0;

	return head + TruncateUtf8(RemoveMinecraftFormatting(_author), nameBudget) + tail;
}

// Face-only skin render, cropped server-side by the image host. Discord fetches this
// URL itself when it renders the message, so we never download or decode a skin.
// The "?v=" bucket busts Discord's (and the host CDN's) cache at most once per
// SKIN_REFRESH_SECONDS; it's offset per name so players don't all roll over at once.
std::string BuildSkinAvatarUrl(const std::string& _username, int _size) {
	std::string safe;
	safe.reserve(_username.size());
	for (const char c : _username) {
		if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
			safe += c;
	}
	if (safe.empty())
		safe = "MHF_Steve";

	const long long now = std::chrono::duration_cast<std::chrono::seconds>(
	                          std::chrono::system_clock::now().time_since_epoch())
	                          .count();
	const long long offset = static_cast<long long>(std::hash<std::string>{}(safe) % SKIN_REFRESH_SECONDS);
	const long long bucket = (now + offset) / SKIN_REFRESH_SECONDS;

	return "https://mc-heads.net/avatar/" + safe + "/" + std::to_string(_size) + "?v=" + std::to_string(bucket);
}

// Clamps to Discord's webhook username rules (1-80 chars, no "discord"/"clyde").
std::string SanitizeWebhookUsername(const std::string& _username) {
	std::string name = RemoveMinecraftFormatting(_username);

	auto maskSubstring = [&name](const std::string& _needle) {
		std::string lower = name;
		std::transform(lower.begin(), lower.end(), lower.begin(),
		               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		size_t pos = 0;
		while ((pos = lower.find(_needle, pos)) != std::string::npos) {
			for (size_t i = 0; i < _needle.size(); ++i) {
				name[pos + i] = '_';
				lower[pos + i] = '_';
			}
			pos += _needle.size();
		}
	};
	maskSubstring("discord");
	maskSubstring("clyde");

	if (name.size() > 80)
		name = name.substr(0, 80);
	if (name.empty())
		name = "Player";
	return name;
}

// Discord users are always shown by their account username (the unique, lowercase handle), never
// by their server nickname or global display name. Display names are free-form Unicode that Beta's
// font can't draw, and they would make the same person look different from one message to the next.
std::string AccountName(const dpp::user& _user) {
	return _user.username;
}

// Discord stores mentions as <@id> / <@!id> / <#id> / <@&id>; Minecraft has no renderer
// for those, so resolve them to readable @name / #name before broadcasting.
std::string ResolveDiscordMentions(const dpp::message& _msg) {
	std::string content = _msg.content;

	for (const auto& [user, member] : _msg.mentions) {
		(void)member;
		const std::string idStr = std::to_string(static_cast<uint64_t>(user.id));
		const std::string label = "@" + AccountName(user);
		ReplaceAll(content, "<@!" + idStr + ">", label);
		ReplaceAll(content, "<@" + idStr + ">", label);
	}

	for (const dpp::snowflake roleId : _msg.mention_roles) {
		const std::string idStr = std::to_string(static_cast<uint64_t>(roleId));
		std::string label = "@role";
		if (const dpp::role* role = dpp::find_role(roleId); role && !role->name.empty())
			label = "@" + role->name;
		ReplaceAll(content, "<@&" + idStr + ">", label);
	}

	for (const dpp::channel& channel : _msg.mention_channels) {
		const std::string idStr = std::to_string(static_cast<uint64_t>(channel.id));
		const std::string label = channel.name.empty() ? "#channel" : ("#" + channel.name);
		ReplaceAll(content, "<#" + idStr + ">", label);
	}

	return content;
}

// Beta's font can't draw emoji, so reactions are shown by label. Custom emoji carry their own
// name; Unicode emoji are looked up in this table (skin tones and the VS16 selector are
// ignored). Anything not listed shows as ":emoji:".
const std::map<std::string, std::string>& UnicodeEmojiLabels() {
	static const std::map<std::string, std::string> labels = {
	    { "👍", "thumbsup" },       { "👎", "thumbsdown" },       { "❤", "heart" },
	    { "💔", "broken_heart" },   { "😀", "grinning" },         { "😃", "smiley" },
	    { "😄", "smile" },          { "😁", "grin" },             { "😆", "laughing" },
	    { "😅", "sweat_smile" },    { "😂", "joy" },              { "🤣", "rofl" },
	    { "😊", "blush" },          { "🙂", "slight_smile" },     { "😉", "wink" },
	    { "😍", "heart_eyes" },     { "😘", "kissing_heart" },    { "😎", "sunglasses" },
	    { "🤔", "thinking" },       { "😮", "open_mouth" },       { "😢", "cry" },
	    { "😭", "sob" },            { "😡", "rage" },             { "😠", "angry" },
	    { "😱", "scream" },         { "😴", "sleeping" },         { "🥺", "pleading_face" },
	    { "🤷", "shrug" },          { "🤦", "facepalm" },         { "💀", "skull" },
	    { "💩", "poop" },           { "🎉", "tada" },             { "🔥", "fire" },
	    { "👀", "eyes" },           { "🙏", "pray" },             { "👏", "clap" },
	    { "🙌", "raised_hands" },   { "💪", "muscle" },           { "👋", "wave" },
	    { "🤝", "handshake" },      { "💯", "100" },              { "✅", "white_check_mark" },
	    { "❌", "x" },              { "❓", "question" },         { "❗", "exclamation" },
	    { "➕", "heavy_plus_sign" }, { "➖", "heavy_minus_sign" }, { "⭐", "star" },
	    { "✨", "sparkles" },       { "⚡", "zap" },              { "🚀", "rocket" },
	    { "🎮", "video_game" },     { "⛏", "pick" },
	};
	return labels;
}

std::string EmojiLabel(const dpp::emoji& _emoji) {
	if (_emoji.id != 0) // custom emoji
		return _emoji.name.empty() ? ":emoji:" : ":" + _emoji.name + ":";

	std::string key = _emoji.name;
	ReplaceAll(key, "\xEF\xB8\x8F", ""); // variation selector 16
	for (unsigned char tone = 0xBB; tone <= 0xBF; ++tone) // skin tone modifiers U+1F3FB..1F3FF
		ReplaceAll(key, std::string("\xF0\x9F\x8F") + static_cast<char>(tone), "");

	const auto& labels = UnicodeEmojiLabels();
	if (const auto it = labels.find(key); it != labels.end())
		return ":" + it->second + ":";
	return ":emoji:";
}

// ---------------------------------------------------------------------------------
// Link lookup
// ---------------------------------------------------------------------------------

// Case-insensitive match on the in-game label.
Link* FindLinkByLabel(Bot& _bot, const std::string& _label) {
	const std::string wanted = Trim(_label);
	for (auto& link : _bot.links) {
		if (EqualsIgnoreCase(link->label, wanted))
			return link.get();
	}
	return nullptr;
}

Link* FindLinkByChannelId(Bot& _bot, const std::string& _id) {
	const std::string wanted = Trim(_id);
	for (auto& link : _bot.links) {
		if (link->channelText == wanted)
			return link.get();
	}
	return nullptr;
}

// The link a Discord event belongs to, among the channels this bot serves.
Link* FindLinkForChannel(Session& _session, dpp::snowflake _channel) {
	for (Link* link : _session.links) {
		if (link->channel == _channel)
			return link;
	}
	return nullptr;
}

std::string LabelList(const Session& _session) {
	std::string out;
	for (const Link* link : _session.links) {
		if (!out.empty())
			out += ", ";
		out += link->label;
	}
	return out;
}

bool CanSend(const Bot& _bot, const Link& _link) {
	return _bot.running.load() && _link.session && _link.session->cluster;
}

// ---------------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------------

std::map<std::string, std::string> ReadProperties(const char* _path) {
	std::map<std::string, std::string> props;
	std::ifstream file(_path);
	if (!file)
		return props;

	std::string line;
	while (std::getline(file, line)) {
		line = Trim(line);
		if (line.empty() || line[0] == '#' || line[0] == '!')
			continue;
		const size_t eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		props[Trim(line.substr(0, eq))] = Trim(line.substr(eq + 1));
	}
	return props;
}

// ---------------------------------------------------------------------------------
// Settings live in bpa_discord.json. Older versions used bpa_discord.properties (plus a
// server.properties fallback) and, briefly, bpa_discord_channels.json; those are converted
// once, automatically, and then removed from the files they came from.
// ---------------------------------------------------------------------------------

constexpr const char* SETTINGS_HELP =
    "// bpa_discord settings (JSON; // and /* */ comments are allowed).\n"
    "//\n"
    "// Global settings (a channel can override prefix, postfix, reactions, mentions and topic_status):\n"
    "//   token             default bot token from the Discord Developer Portal (enable the Message Content Intent)\n"
    "//   guild_id          optional: register slash commands to this server instantly (otherwise globally, which\n"
    "//                     can take up to an hour to show up)\n"
    "//   prefix, postfix   text around a Discord user's name in-game, max 4 visible characters each.\n"
    "//                     Colour codes like &9 are free. Defaults: [ and ]. \"\" means none.\n"
    "//   reactions         show \"[name] reacted with :thumbsup:\" in-game for Discord reactions (default true)\n"
    "//   mentions          turn \"@username\" in player chat into a real Discord ping when that user is in the\n"
    "//                     channel's server (default false). Only that one user is pinged, never @everyone.\n"
    "//   receive           \"all\" (default): players hear every channel; \"selected\": only the channel they\n"
    "//                     picked with /discord select\n"
    "//   topic_status      show live server status in the channel topics. OVERWRITES the topic and needs the\n"
    "//                     Manage Channels permission (default false)\n"
    "//   topic_online      topic while running; {count} = players online\n"
    "//   topic_offline     topic set when the server shuts down\n"
    "//   crash_reports     post the crash log to the channels when the server crashes (default true)\n"
    "//   execute_role_ids, execute_user_ids\n"
    "//                     Discord ids allowed to use /execute. The command is only enabled when one is set;\n"
    "//                     a role match OR a user match is enough.\n"
    "//\n"
    "// channels: one entry per bridged Discord channel; they can use different webhooks, bots and even\n"
    "// different Discord servers. The FIRST entry is the default channel players talk through when they join.\n"
    "//   label         what players type in /discord select <label>. Required, unique, max 32 characters.\n"
    "//   channel_id    the channel to bridge (required)\n"
    "//   webhook_url   optional webhook of the SAME channel: chat is relayed under each player's own name and\n"
    "//                 skin face. Leave out to relay chat as the bot.\n"
    "//   bot_token     optional bot for this channel; falls back to the global token. Channels with the same\n"
    "//                 token share one bot connection.\n"
    "//   guild_id, prefix, postfix, reactions, mentions, topic_status: optional per-channel overrides of the global\n"
    "//                 settings. Leave a key out to use the global value.\n";

struct Settings {
	Config config;
	std::vector<LinkSpec> specs;
};

// ---------------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------------

// Text value of a JSON key; numbers are accepted too (ids are often pasted as numbers).
std::string JsonText(const nlohmann::json& _obj, const char* _key) {
	const auto it = _obj.find(_key);
	if (it == _obj.end())
		return {};
	if (it->is_string())
		return Trim(it->get<std::string>());
	if (it->is_number_unsigned())
		return std::to_string(it->get<uint64_t>());
	if (it->is_number_integer())
		return std::to_string(it->get<int64_t>());
	return {};
}

// Only a string counts as "set"; a missing key or null means "use the global setting".
std::optional<std::string> JsonOptionalText(const nlohmann::json& _obj, const char* _key) {
	const auto it = _obj.find(_key);
	if (it == _obj.end() || !it->is_string())
		return std::nullopt;
	return it->get<std::string>();
}

std::optional<bool> JsonOptionalBool(const nlohmann::json& _obj, const char* _key) {
	const auto it = _obj.find(_key);
	if (it == _obj.end())
		return std::nullopt;
	if (it->is_boolean())
		return it->get<bool>();
	if (it->is_string()) {
		const std::string text = it->get<std::string>();
		const bool asTrue = ParseBool(text, true);
		if (asTrue == ParseBool(text, false)) // recognised, so both defaults agree
			return asTrue;
	}
	return std::nullopt;
}

// An array of ids (strings or numbers), or one comma-separated string.
std::vector<dpp::snowflake> JsonSnowflakeList(const nlohmann::json& _obj, const char* _key) {
	const auto it = _obj.find(_key);
	if (it == _obj.end())
		return {};
	if (it->is_string())
		return ParseSnowflakeList(it->get<std::string>());

	std::vector<dpp::snowflake> out;
	if (it->is_array()) {
		for (const auto& value : *it) {
			std::string text;
			if (value.is_string())
				text = Trim(value.get<std::string>());
			else if (value.is_number_unsigned())
				text = std::to_string(value.get<uint64_t>());
			if (const dpp::snowflake id = ParseSnowflake(text); id != 0)
				out.push_back(id);
		}
	}
	return out;
}

void ParseChannelEntries(const nlohmann::json& _array, std::vector<LinkSpec>& _out) {
	for (const auto& item : _array) {
		if (!item.is_object()) {
			LogNow(Level::Warn, "Ignoring a channel entry that is not an object");
			continue;
		}
		LinkSpec spec;
		spec.label = JsonText(item, "label");
		spec.channelId = JsonText(item, "channel_id");
		spec.webhookUrl = JsonText(item, "webhook_url");
		spec.botToken = JsonText(item, "bot_token");
		if (spec.botToken.empty())
			spec.botToken = JsonText(item, "token");
		spec.guildId = JsonText(item, "guild_id");
		spec.prefix = JsonOptionalText(item, "prefix");
		spec.postfix = JsonOptionalText(item, "postfix");
		spec.reactions = JsonOptionalBool(item, "reactions");
		spec.mentions = JsonOptionalBool(item, "mentions");
		spec.topicStatus = JsonOptionalBool(item, "topic_status");
		_out.push_back(std::move(spec));
	}
}

// Parses the contents of bpa_discord.json. On failure returns false and says why in *_error.
bool ParseSettings(const std::string& _text, Settings& _out, std::string* _error) {
	nlohmann::json root;
	try {
		root = nlohmann::json::parse(_text, nullptr, true, /*ignore_comments=*/true);
	} catch (const std::exception& e) {
		if (_error)
			*_error = e.what();
		return false;
	}
	if (!root.is_object()) {
		if (_error)
			*_error = "the file must contain a JSON object ({ ... })";
		return false;
	}

	Config& cfg = _out.config;
	cfg.token = JsonText(root, "token");
	cfg.guildId = JsonText(root, "guild_id");

	auto readAffix = [&](const char* _key, std::string& _target) {
		const auto text = JsonOptionalText(root, _key);
		if (!text)
			return;
		bool cut = false;
		_target = SanitizeAffix(*text, &cut);
		if (cut)
			LogNow(Level::Warn, std::format("\"{}\" is longer than {} characters and was cut to \"{}\"", _key,
			                                AFFIX_MAX_CHARS, RemoveMinecraftFormatting(_target)));
	};
	readAffix("prefix", cfg.prefix);
	readAffix("postfix", cfg.postfix);

	cfg.reactions = JsonOptionalBool(root, "reactions").value_or(true);
	cfg.mentions = JsonOptionalBool(root, "mentions").value_or(false);
	cfg.receive = ToLower(JsonText(root, "receive")) == "selected" ? ReceiveMode::Selected : ReceiveMode::All;
	cfg.topicEnabled = JsonOptionalBool(root, "topic_status").value_or(false);
	if (const std::string v = JsonText(root, "topic_online"); !v.empty())
		cfg.topicOnline = v;
	if (const std::string v = JsonText(root, "topic_offline"); !v.empty())
		cfg.topicOffline = v;
	cfg.crashReports = JsonOptionalBool(root, "crash_reports").value_or(true);
	cfg.executeRoles = JsonSnowflakeList(root, "execute_role_ids");
	cfg.executeUsers = JsonSnowflakeList(root, "execute_user_ids");

	const auto channels = root.find("channels");
	if (channels != root.end() && channels->is_array())
		ParseChannelEntries(*channels, _out.specs);
	else
		LogNow(Level::Warn, "\"channels\" is missing or is not an array");
	return true;
}

// ---------------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------------

std::string JsonQuote(const std::string& _s) {
	std::string out = "\"";
	for (const unsigned char c : _s) {
		switch (c) {
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (c < 0x20)
				out += std::format("\\u{:04x}", static_cast<unsigned>(c));
			else
				out += static_cast<char>(c);
		}
	}
	return out + "\"";
}

// Colour codes are easier to type as "&9" than as a literal section sign.
std::string AffixForFile(std::string _affix) {
	ReplaceAll(_affix, "\xC2\xA7", "&");
	return _affix;
}

// Writes a file via a temporary, so a failure never leaves a half-written settings file behind.
bool WriteTextFile(const std::string& _path, const std::string& _text) {
	const std::string tmp = _path + ".tmp";
	{
		std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
		if (!file)
			return false;
		file << _text;
		file.flush();
		if (!file)
			return false;
	}
	std::error_code ec;
	std::filesystem::rename(tmp, _path, ec);
	if (ec) {
		std::filesystem::remove(tmp, ec);
		return false;
	}
	return true;
}

// Renders bpa_discord.json. _includeEmpty also writes empty webhook/token/guild keys, which is
// what the first-run template wants.
std::string BuildSettingsJson(const Config& _c, const std::vector<LinkSpec>& _specs, bool _includeEmpty) {
	std::string out = SETTINGS_HELP;
	out += "{\n";

	auto idList = [](const std::vector<dpp::snowflake>& _ids) {
		std::string text = "[";
		for (size_t i = 0; i < _ids.size(); ++i)
			text += (i ? ", " : "") + JsonQuote(std::to_string(static_cast<uint64_t>(_ids[i])));
		return text + "]";
	};
	const auto boolText = [](bool b) { return std::string(b ? "true" : "false"); };

	const std::vector<std::pair<std::string, std::string>> globals = {
		{ "token", JsonQuote(_c.token) },
		{ "guild_id", JsonQuote(_c.guildId) },
		{ "prefix", JsonQuote(AffixForFile(_c.prefix)) },
		{ "postfix", JsonQuote(AffixForFile(_c.postfix)) },
		{ "reactions", boolText(_c.reactions) },
		{ "mentions", boolText(_c.mentions) },
		{ "receive", JsonQuote(_c.receive == ReceiveMode::Selected ? "selected" : "all") },
		{ "topic_status", boolText(_c.topicEnabled) },
		{ "topic_online", JsonQuote(_c.topicOnline) },
		{ "topic_offline", JsonQuote(_c.topicOffline) },
		{ "crash_reports", boolText(_c.crashReports) },
		{ "execute_role_ids", idList(_c.executeRoles) },
		{ "execute_user_ids", idList(_c.executeUsers) },
	};
	for (const auto& [key, value] : globals)
		out += "\t" + JsonQuote(key) + ": " + value + ",\n";

	out += "\t\"channels\": [";
	for (size_t i = 0; i < _specs.size(); ++i) {
		const LinkSpec& s = _specs[i];
		std::vector<std::string> fields;
		const auto add = [&](const char* key, const std::string& value) {
			fields.push_back(JsonQuote(key) + ": " + value);
		};
		const auto addText = [&](const char* key, const std::string& value) {
			if (_includeEmpty || !value.empty())
				add(key, JsonQuote(value));
		};
		add("label", JsonQuote(s.label));
		add("channel_id", JsonQuote(s.channelId));
		addText("webhook_url", s.webhookUrl);
		addText("bot_token", s.botToken);
		addText("guild_id", s.guildId);
		if (s.prefix)
			add("prefix", JsonQuote(AffixForFile(*s.prefix)));
		if (s.postfix)
			add("postfix", JsonQuote(AffixForFile(*s.postfix)));
		if (s.reactions)
			add("reactions", boolText(*s.reactions));
		if (s.mentions)
			add("mentions", boolText(*s.mentions));
		if (s.topicStatus)
			add("topic_status", boolText(*s.topicStatus));

		out += i ? ",\n\t\t{\n" : "\n\t\t{\n";
		for (size_t f = 0; f < fields.size(); ++f)
			out += "\t\t\t" + fields[f] + (f + 1 < fields.size() ? ",\n" : "\n");
		out += "\t\t}";
	}
	out += "\n\t]\n}\n";
	return out;
}

// An entry with nothing filled in, so a fresh file shows what goes where.
LinkSpec PlaceholderChannel() {
	LinkSpec spec;
	spec.label = "main";
	return spec;
}

// ---------------------------------------------------------------------------------
// Migration from the old formats
// ---------------------------------------------------------------------------------

const std::vector<std::string>& LegacyPropertyKeys() {
	static const std::vector<std::string> keys = {
		"discord-token",         "discord-channel-id",       "discord-guild-id",         "discord-webhook-url",
		"discord-prefix",        "discord-postfix",          "discord-reactions",        "discord-receive",
		"discord-topic-status",  "discord-topic-online",     "discord-topic-offline",    "discord-crash-reports",
		"discord-execute-role-ids", "discord-execute-user-ids",
	};
	return keys;
}

bool IsLegacyKey(const std::string& _key) {
	const auto& keys = LegacyPropertyKeys();
	return std::find(keys.begin(), keys.end(), _key) != keys.end();
}

bool HasLegacyKeys(const std::map<std::string, std::string>& _props) {
	return std::any_of(_props.begin(), _props.end(), [](const auto& kv) { return IsLegacyKey(kv.first); });
}

// The old properties, as a Config plus the single channel the old format could describe.
Config ConfigFromProperties(const std::map<std::string, std::string>& _own,
                            const std::map<std::string, std::string>& _fallback, std::string& _channelId,
                            std::string& _webhookUrl) {
	auto get = [&](const char* _key) {
		if (auto it = _own.find(_key); it != _own.end() && !it->second.empty())
			return it->second;
		if (auto it = _fallback.find(_key); it != _fallback.end())
			return it->second;
		return std::string{};
	};

	Config cfg;
	cfg.token = get("discord-token");
	cfg.guildId = get("discord-guild-id");
	_channelId = get("discord-channel-id");
	_webhookUrl = get("discord-webhook-url");

	// An empty prefix/postfix was a valid choice ("none"), so only a missing key means "default".
	auto readAffix = [&](const char* _key, std::string& _target) {
		const auto it = _own.find(_key);
		if (it == _own.end())
			return;
		bool cut = false;
		_target = SanitizeAffix(it->second, &cut);
		if (cut)
			LogNow(Level::Warn, std::format("{} is longer than {} characters and was cut to \"{}\"", _key,
			                                AFFIX_MAX_CHARS, RemoveMinecraftFormatting(_target)));
	};
	readAffix("discord-prefix", cfg.prefix);
	readAffix("discord-postfix", cfg.postfix);

	cfg.reactions = ParseBool(get("discord-reactions"), true);
	cfg.receive = ToLower(Trim(get("discord-receive"))) == "selected" ? ReceiveMode::Selected : ReceiveMode::All;
	cfg.topicEnabled = ParseBool(get("discord-topic-status"), false);
	if (const std::string v = get("discord-topic-online"); !v.empty())
		cfg.topicOnline = v;
	if (const std::string v = get("discord-topic-offline"); !v.empty())
		cfg.topicOffline = v;
	cfg.crashReports = ParseBool(get("discord-crash-reports"), true);
	cfg.executeRoles = ParseSnowflakeList(get("discord-execute-role-ids"));
	cfg.executeUsers = ParseSnowflakeList(get("discord-execute-user-ids"));
	return cfg;
}

enum class ChannelFile { Missing, Ok, Broken };

// The short-lived bpa_discord_channels.json: a bare JSON array of channel entries.
ChannelFile ReadChannelArray(const char* _path, std::vector<LinkSpec>& _out) {
	std::ifstream file(_path, std::ios::binary);
	if (!file)
		return ChannelFile::Missing;
	std::stringstream buffer;
	buffer << file.rdbuf();

	try {
		const nlohmann::json root = nlohmann::json::parse(buffer.str(), nullptr, true, /*ignore_comments=*/true);
		if (!root.is_array())
			return ChannelFile::Broken;
		ParseChannelEntries(root, _out);
		return ChannelFile::Ok;
	} catch (const std::exception&) {
		return ChannelFile::Broken;
	}
}

// Removes the discord-* keys from a .properties file. A file that ends up with nothing but
// comments and blank lines is deleted when _deleteWhenEmpty is set. Returns false if the file
// couldn't be updated.
bool StripLegacyKeys(const char* _path, bool _deleteWhenEmpty) {
	std::vector<std::string> kept;
	bool removedAny = false;
	bool otherContent = false;
	{
		std::ifstream in(_path, std::ios::binary);
		if (!in)
			return true; // nothing there to clean up
		std::string line;
		while (std::getline(in, line)) {
			const std::string trimmed = Trim(line);
			if (!trimmed.empty() && trimmed[0] != '#' && trimmed[0] != '!') {
				const size_t eq = trimmed.find('=');
				const std::string key = Trim(eq == std::string::npos ? trimmed : trimmed.substr(0, eq));
				if (IsLegacyKey(key)) {
					removedAny = true;
					continue;
				}
				otherContent = true;
			}
			kept.push_back(line);
		}
	}
	if (!removedAny)
		return true;

	std::error_code ec;
	if (_deleteWhenEmpty && !otherContent) {
		std::filesystem::remove(_path, ec);
		return !ec;
	}

	std::string text;
	for (const std::string& line : kept)
		text += line + "\n";
	return WriteTextFile(_path, text);
}

enum class Migration { NothingToMigrate, Migrated, Failed };

// Converts the old configuration into bpa_discord.json, checks that the new file reads back
// correctly, and only then removes the old settings from the files they came from.
Migration MigrateLegacySettings() {
	const auto own = ReadProperties(CONFIG_FILE);
	const auto server = ReadProperties(SERVER_CONFIG_FILE);
	const bool fromOwn = HasLegacyKeys(own);
	const bool fromServer = HasLegacyKeys(server);
	const bool fromChannels = std::ifstream(CHANNELS_FILE).good();
	if (!fromOwn && !fromServer && !fromChannels)
		return Migration::NothingToMigrate;

	std::vector<LinkSpec> specs;
	if (fromChannels && ReadChannelArray(CHANNELS_FILE, specs) == ChannelFile::Broken) {
		LogNow(Level::Error, std::string("Couldn't read ") + CHANNELS_FILE +
		                         " while converting the old settings; fix or delete it and restart. Nothing was changed.");
		return Migration::Failed;
	}

	std::string channelId, webhookUrl;
	const Config cfg = ConfigFromProperties(own, server, channelId, webhookUrl);

	if (!channelId.empty()) {
		if (specs.empty()) {
			LinkSpec legacy;
			legacy.label = "main";
			legacy.channelId = channelId;
			legacy.webhookUrl = webhookUrl;
			specs.push_back(std::move(legacy));
		} else {
			LogNow(Level::Warn, "discord-channel-id was ignored, as before, because channels were already "
			                    "listed in " + std::string(CHANNELS_FILE) + ".");
		}
	}
	const bool placeholder = specs.empty();
	if (placeholder)
		specs.push_back(PlaceholderChannel());

	const std::string text = BuildSettingsJson(cfg, specs, placeholder);
	if (!WriteTextFile(SETTINGS_FILE, text)) {
		LogNow(Level::Error, std::string("Couldn't write ") + SETTINGS_FILE + "; the old settings were left untouched.");
		return Migration::Failed;
	}

	Settings check;
	std::string error;
	const bool readsBack = ParseSettings(text, check, &error) && check.specs.size() == specs.size() &&
	                       check.config.token == cfg.token && check.config.guildId == cfg.guildId &&
	                       check.config.prefix == cfg.prefix && check.config.postfix == cfg.postfix;
	if (!readsBack) {
		LogNow(Level::Error, std::string("The converted ") + SETTINGS_FILE +
		                         " did not read back correctly; the old settings were left untouched.");
		std::error_code ec;
		std::filesystem::remove(SETTINGS_FILE, ec); // so the next start tries again
		return Migration::Failed;
	}

	// Safe now: everything is in the new file. The old files are never written to again.
	std::string cleanupProblems;
	if (fromOwn && !StripLegacyKeys(CONFIG_FILE, true))
		cleanupProblems += std::string(" ") + CONFIG_FILE;
	if (fromServer && !StripLegacyKeys(SERVER_CONFIG_FILE, false))
		cleanupProblems += std::string(" ") + SERVER_CONFIG_FILE;
	if (fromChannels) {
		std::error_code ec;
		std::filesystem::remove(CHANNELS_FILE, ec);
		if (ec)
			cleanupProblems += std::string(" ") + CHANNELS_FILE;
	}

	std::string sources;
	if (fromOwn)
		sources += std::string(CONFIG_FILE);
	if (fromServer)
		sources += std::string(sources.empty() ? "" : ", ") + SERVER_CONFIG_FILE;
	if (fromChannels)
		sources += std::string(sources.empty() ? "" : ", ") + CHANNELS_FILE;
	LogNow(Level::Info, "Converted the old settings from " + sources + " to " + SETTINGS_FILE +
	                        " and removed them from the old file(s). Edit " + SETTINGS_FILE + " from now on.");
	if (!cleanupProblems.empty())
		LogNow(Level::Warn, "Couldn't remove the old settings from:" + cleanupProblems +
		                        ". They are no longer used; delete the discord-* entries by hand.");
	return Migration::Migrated;
}

// ---------------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------------

// Reads bpa_discord.json, creating it first (from the old settings if there are any, otherwise
// from a template) when it doesn't exist. Returns false when there are no usable settings.
bool LoadSettings(Settings& _out) {
	if (!std::ifstream(SETTINGS_FILE).good()) {
		switch (MigrateLegacySettings()) {
		case Migration::Failed:
			return false;
		case Migration::NothingToMigrate:
			if (!WriteTextFile(SETTINGS_FILE, BuildSettingsJson(Config{}, { PlaceholderChannel() }, true))) {
				LogNow(Level::Warn, std::string("Couldn't create ") + SETTINGS_FILE);
				return false;
			}
			LogNow(Level::Warn, std::string("Generated ") + SETTINGS_FILE + "; fill it in and restart the server.");
			break;
		case Migration::Migrated:
			break;
		}
	} else if (HasLegacyKeys(ReadProperties(CONFIG_FILE))) {
		LogNow(Level::Warn, std::string(CONFIG_FILE) + " is no longer used; its settings belong in " + SETTINGS_FILE + ".");
	}

	std::ifstream file(SETTINGS_FILE, std::ios::binary);
	std::stringstream buffer;
	buffer << file.rdbuf();

	std::string error;
	if (!ParseSettings(buffer.str(), _out, &error)) {
		LogNow(Level::Error, std::string("Couldn't parse ") + SETTINGS_FILE + ": " + error);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------------
// Discord output (safe to call from the server thread; callbacks log asynchronously)
// ---------------------------------------------------------------------------------

dpp::message MakeMessage(const Link& _link, const std::string& _content) {
	dpp::message msg(_link.channel, _content);
	// Player-controlled text must never be able to ping @everyone, roles or users.
	msg.set_allowed_mentions(false, false, false, false, {}, {});
	return msg;
}

void SendConfirmCallbackLog(Bot* _bot, const Link* _link, const char* _what,
                            const dpp::confirmation_callback_t& _result) {
	if (_result.is_error())
		LogAsync(*_bot, Level::Warn,
		         std::string("Failed to send ") + _what + " to '" + _link->label + "': " + _result.get_error().message);
}

// A send that takes longer than this is reported: a slow or stalled Discord connection is what
// makes messages arrive late, or several at once.
constexpr long long SLOW_SEND_WARN_MS = 2000;

// Completion callback for fire-and-forget sends: logs failures, and sends that took suspiciously
// long. Runs on a D++ thread, so it only logs through the queue.
std::function<void(const dpp::confirmation_callback_t&)> SendCallback(Bot* _bot, const Link* _link, const char* _what) {
	const auto sentAt = std::chrono::steady_clock::now();
	return [_bot, _link, _what, sentAt](const dpp::confirmation_callback_t& _result) {
		SendConfirmCallbackLog(_bot, _link, _what, _result);
		const auto ms =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - sentAt).count();
		if (ms >= SLOW_SEND_WARN_MS)
			LogAsync(*_bot, Level::Warn,
			         std::format("Sending {} to '{}' took {} ms; Discord or the network is slow, so Discord "
			                     "messages will show up late.",
			                     _what, _link->label, ms));
	};
}

// ---------------------------------------------------------------------------------
// @mentions: "@gamer53" in player chat becomes a real ping when that user is in the channel's
// Discord server. Names are looked up through the guild member search endpoint (the bot has to be
// in that server) and the answers are remembered for a while.
// ---------------------------------------------------------------------------------

// Discord usernames are 2 to 32 characters of a-z, 0-9, "_" and ".".
constexpr size_t MENTION_NAME_MIN = 2;
constexpr size_t MENTION_NAME_MAX = 32;
// Distinct names looked up per chat message; further ones stay plain text.
constexpr size_t MENTION_MAX_LOOKUPS = 5;
constexpr long long MENTION_FOUND_SECONDS = 10 * 60;
constexpr long long MENTION_MISSING_SECONDS = 5 * 60;
constexpr long long MENTION_ERROR_SECONDS = 60;
constexpr size_t MENTION_CACHE_MAX = 512;

struct MentionCandidate {
	size_t start;       // position of the "@"
	size_t length;      // "@" plus the name
	std::string name;   // lower-case, without the "@"
};

bool IsMentionNameChar(char _c) {
	const unsigned char c = static_cast<unsigned char>(_c);
	return std::isalnum(c) != 0 || c == '_' || c == '.';
}

// Finds "@name" in chat text. An "@" glued to a preceding word ("me@example.com") is not a mention,
// and neither are @everyone and @here.
std::vector<MentionCandidate> FindMentionCandidates(const std::string& _text) {
	std::vector<MentionCandidate> found;
	for (size_t i = 0; i < _text.size(); ++i) {
		if (_text[i] != '@')
			continue;
		if (i > 0 && IsMentionNameChar(_text[i - 1]))
			continue;

		size_t end = i + 1;
		while (end < _text.size() && IsMentionNameChar(_text[end]))
			++end;
		const size_t runEnd = end;
		while (end > i + 1 && _text[end - 1] == '.') // a full stop ending the sentence
			--end;

		const size_t length = end - (i + 1);
		i = runEnd - 1;
		if (length < MENTION_NAME_MIN || length > MENTION_NAME_MAX)
			continue;

		std::string name = ToLower(_text.substr(end - length, length));
		if (name == "everyone" || name == "here")
			continue;
		found.push_back({ end - length - 1, length + 1, std::move(name) });
	}
	return found;
}

// True when the name has a cached result; _id is 0 when it is known not to resolve.
bool MentionCacheGet(Link& _link, const std::string& _name, uint64_t& _id) {
	std::lock_guard lock(_link.mentionMutex);
	const auto it = _link.mentionCache.find(_name);
	if (it == _link.mentionCache.end())
		return false;
	if (std::chrono::steady_clock::now() >= it->second.expires) {
		_link.mentionCache.erase(it);
		return false;
	}
	_id = it->second.id;
	return true;
}

void MentionCachePut(Link& _link, const std::string& _name, uint64_t _id, long long _seconds) {
	std::lock_guard lock(_link.mentionMutex);
	if (_link.mentionCache.size() >= MENTION_CACHE_MAX)
		_link.mentionCache.clear();
	_link.mentionCache[_name] = { _id, std::chrono::steady_clock::now() + std::chrono::seconds(_seconds) };
}

// Calls _done with the Discord server id of the link's channel (0 if it couldn't be found).
// May call back on a D++ thread.
void WithGuildId(Bot* _bot, Link* _link, std::function<void(uint64_t)> _done) {
	if (const dpp::snowflake configured = ParseSnowflake(_link->guildId); configured != 0) {
		_done(static_cast<uint64_t>(configured));
		return;
	}
	if (const uint64_t known = _link->resolvedGuild.load(); known != 0) {
		_done(known);
		return;
	}
	_link->session->cluster->channel_get(_link->channel, [_bot, _link, _done](const dpp::confirmation_callback_t& _result) {
		if (_result.is_error()) {
			LogAsync(*_bot, Level::Warn,
			         "Couldn't read the Discord server of channel '" + _link->label +
			             "', so @mentions are left as plain text: " + _result.get_error().message);
			_done(0);
			return;
		}
		const uint64_t guild = static_cast<uint64_t>(_result.get<dpp::channel>().guild_id);
		_link->resolvedGuild.store(guild);
		_done(guild);
	});
}

// Looks one name up in the server's member list. The exact username wins; otherwise a nickname or
// display name counts, but only when exactly one member has it. _done gets 0 when nobody matches.
// Runs on D++ threads.
void LookupMention(Bot* _bot, Link* _link, uint64_t _guild, const std::string& _name,
                   std::function<void(uint64_t)> _done) {
	const std::string url = "https://discord.com/api/v10/guilds/" + std::to_string(_guild) +
	                        "/members/search?limit=10&query=" + _name; // names are [a-z0-9_.] only

	_link->session->cluster->request(
	    url, dpp::m_get,
	    [_bot, _link, _name, _done](const dpp::http_request_completion_t& _r) {
		    if (_r.status < 200 || _r.status >= 300) {
			    LogAsync(*_bot, Level::Warn,
			             std::format("Couldn't look up @{} in channel '{}' (HTTP {}); the mention is left as plain "
			                         "text. Is the bot a member of that Discord server?",
			                         _name, _link->label, _r.status));
			    MentionCachePut(*_link, _name, 0, MENTION_ERROR_SECONDS);
			    _done(0);
			    return;
		    }

		    uint64_t byUsername = 0;
		    std::vector<uint64_t> byOtherName;
		    try {
			    const nlohmann::json members = nlohmann::json::parse(_r.body);
			    if (members.is_array()) {
				    for (const auto& member : members) {
					    const auto userIt = member.find("user");
					    if (userIt == member.end() || !userIt->is_object())
						    continue;
					    const dpp::snowflake id = ParseSnowflake(JsonText(*userIt, "id"));
					    if (id == 0)
						    continue;
					    const uint64_t idValue = static_cast<uint64_t>(id);

					    if (ToLower(JsonText(*userIt, "username")) == _name) {
						    byUsername = idValue;
						    break;
					    }
					    const bool otherMatch = ToLower(JsonText(member, "nick")) == _name ||
					                            ToLower(JsonText(*userIt, "global_name")) == _name;
					    if (otherMatch && std::find(byOtherName.begin(), byOtherName.end(), idValue) == byOtherName.end())
						    byOtherName.push_back(idValue);
				    }
			    }
		    } catch (const std::exception&) {
			    // An unreadable answer is treated like "nobody found".
		    }

		    const uint64_t id = byUsername != 0 ? byUsername : (byOtherName.size() == 1 ? byOtherName[0] : 0);
		    MentionCachePut(*_link, _name, id, id != 0 ? MENTION_FOUND_SECONDS : MENTION_MISSING_SECONDS);
		    _done(id);
	    },
	    "", "application/json",
	    { { "Authorization", "Bot " + _link->session->cluster->token },
	      { "User-Agent", "DiscordBot (bpa_discord, 1.0)" } });
}

// Posts one chat line. Only the users in _pings can be pinged; everything else never can.
void PostPlayerChat(Bot* _bot, Link* _link, const std::string& _username, const std::string& _content,
                    const std::vector<dpp::snowflake>& _pings) {
	if (!CanSend(*_bot, *_link))
		return;

	dpp::cluster& cluster = *_link->session->cluster;

	if (_link->hasWebhook) {
		dpp::webhook wh = _link->webhook;
		wh.name = SanitizeWebhookUsername(_username);
		wh.avatar_url = BuildSkinAvatarUrl(_username, 128);

		dpp::message msg(_content);
		msg.set_allowed_mentions(false, false, false, false, _pings, {});
		cluster.execute_webhook(wh, msg, false, 0, "", SendCallback(_bot, _link, "chat via webhook"));
		return;
	}

	// No webhook configured for this channel: plain message under the bot's identity.
	dpp::message msg = MakeMessage(*_link, std::format("[{}] {}", RemoveMinecraftFormatting(_username), _content));
	msg.set_allowed_mentions(false, false, false, false, _pings, {});
	cluster.message_create(msg, SendCallback(_bot, _link, "chat message"));
}

// Sends one player's chat message to the channel they are currently talking through.
void SendPlayerChat(Bot& _bot, Link& _link, const std::string& _username, const std::string& _message) {
	if (!CanSend(_bot, _link))
		return;

	const std::string content = RemoveMinecraftFormatting(_message);
	if (content.empty())
		return;

	Bot* bot = &_bot;
	Link* link = &_link;

	std::vector<MentionCandidate> candidates;
	if (_link.mentions)
		candidates = FindMentionCandidates(content);
	if (candidates.empty()) {
		PostPlayerChat(bot, link, _username, content, {});
		return;
	}

	// Distinct names, capped. Names that were seen recently are answered from the cache; only the
	// rest needs a round trip to Discord.
	struct State {
		std::mutex mutex;
		std::map<std::string, uint64_t> ids; // lower-case name -> user id (0 = no such user)
		size_t pending = 0;
	};
	auto state = std::make_shared<State>();
	std::vector<std::string> toLookup;
	std::vector<std::string> seen;
	for (const MentionCandidate& c : candidates) {
		if (std::find(seen.begin(), seen.end(), c.name) != seen.end())
			continue;
		if (seen.size() >= MENTION_MAX_LOOKUPS)
			break;
		seen.push_back(c.name);
		uint64_t id = 0;
		if (MentionCacheGet(_link, c.name, id))
			state->ids[c.name] = id;
		else
			toLookup.push_back(c.name);
	}

	// Rewrites the resolved names as <@id> (last to first, so positions stay valid) and posts.
	const std::string username = _username;
	std::function<void()> finish = [bot, link, state, candidates, content, username]() {
		std::string text = content;
		std::vector<dpp::snowflake> pings;
		std::lock_guard lock(state->mutex);
		for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) {
			const auto found = state->ids.find(it->name);
			if (found == state->ids.end() || found->second == 0)
				continue;
			text.replace(it->start, it->length, "<@" + std::to_string(found->second) + ">");
			const dpp::snowflake id{ found->second };
			if (std::find(pings.begin(), pings.end(), id) == pings.end())
				pings.push_back(id);
		}
		PostPlayerChat(bot, link, username, text, pings);
	};

	if (toLookup.empty()) {
		finish();
		return;
	}

	state->pending = toLookup.size();
	WithGuildId(bot, link, [bot, link, state, toLookup, finish](uint64_t _guild) {
		if (_guild == 0) {
			finish(); // couldn't find the server: send the text as it is
			return;
		}
		for (const std::string& name : toLookup) {
			LookupMention(bot, link, _guild, name, [state, name, finish](uint64_t _id) {
				bool last = false;
				{
					std::lock_guard lock(state->mutex);
					state->ids[name] = _id;
					last = --state->pending == 0;
				}
				if (last)
					finish();
			});
		}
	});
}

// Join/leave embeds go to every bridged channel.
void SendPlayerEvent(Bot& _bot, const std::string& _rawUsername, bool _joined, size_t _onlineCount) {
	if (!_bot.running.load())
		return;

	const std::string username = RemoveMinecraftFormatting(_rawUsername);

	dpp::embed embed;
	embed.set_color(_joined ? 0x55FF55 : 0xFF5555)
	    .set_author(username, "", BuildSkinAvatarUrl(username, 256))
	    .set_description(std::format("**{}** {} the game", username, _joined ? "joined" : "left"))
	    .set_footer(dpp::embed_footer().set_text(std::format("{} player{} online", _onlineCount, _onlineCount == 1 ? "" : "s")));

	Bot* bot = &_bot;
	for (auto& linkPtr : _bot.links) {
		Link* link = linkPtr.get();
		if (!CanSend(_bot, *link))
			continue;

		dpp::message msg(link->channel, embed);
		msg.set_allowed_mentions(false, false, false, false, {}, {});
		link->session->cluster->message_create(msg, SendCallback(bot, link, "join/leave embed"));
	}
}

// Server started/stopped style notices go to every bridged channel.
void SendNotice(Bot& _bot, const std::string& _text, uint32_t _color) {
	if (!_bot.running.load())
		return;

	dpp::embed embed;
	embed.set_color(_color).set_description(_text);

	Bot* bot = &_bot;
	for (auto& linkPtr : _bot.links) {
		Link* link = linkPtr.get();
		if (!CanSend(_bot, *link))
			continue;

		dpp::message msg(link->channel, embed);
		link->session->cluster->message_create(msg, SendCallback(bot, link, "notice"));
	}
}

// Sets the channel topic. Fetches the channel first and edits that object, so only the topic
// changes and the channel's other settings are written back untouched. The callback runs on
// a D++ thread. Needs the Manage Channels permission.
void SetChannelTopic(dpp::cluster& _cluster, dpp::snowflake _channel, const std::string& _topic,
                     std::function<void(bool ok, const std::string& error)> _done) {
	nlohmann::json body = { { "topic", _topic } };
	const std::string url =
	    "https://discord.com/api/v10/channels/" + std::to_string(static_cast<uint64_t>(_channel));

	_cluster.request(
	    url, dpp::m_patch,
	    [_done](const dpp::http_request_completion_t& r) {
		    if (r.status >= 200 && r.status < 300)
			    _done(true, "");
		    else
			    _done(false, "HTTP " + std::to_string(r.status) + ": " + r.body);
	    },
	    body.dump(), "application/json",
	    { { "Authorization", "Bot " + _cluster.token },
	      { "User-Agent", "DiscordBot (bpa_discord, 1.0)" } });
}

// ---------------------------------------------------------------------------------
// Player registry (shared between the server thread and D++ threads)
// ---------------------------------------------------------------------------------

std::vector<std::string> OnlineNames(Bot& _bot) {
	std::lock_guard lock(_bot.mutex);
	std::vector<std::string> names;
	names.reserve(_bot.players.size());
	for (const auto& p : _bot.players)
		names.push_back(p.name);
	return names;
}

// Server thread only. Every channel with topic status on gets its own rate-limit window, since
// Discord limits edits per channel.
void MarkTopicsDirty(Bot& _bot) {
	for (auto& link : _bot.links) {
		if (link->topicEnabled)
			link->topicDirty.store(true);
	}
}

// Server thread only. Pushes the current player count to the channel topic when it changed
// and the rate-limit window allows. Several joins/leaves in a row collapse into one edit.
void PumpLinkTopic(Bot& _bot, Link& _link) {
	if (!_link.topicEnabled || !_link.topicDirty.load() || !CanSend(_bot, _link))
		return;
	if (_link.topicInFlight.load())
		return;

	const auto now = std::chrono::steady_clock::now();
	if (_link.topicEverSent && now - _link.lastTopicSend < TOPIC_MIN_INTERVAL)
		return;

	_link.topicDirty.store(false);
	_link.topicInFlight.store(true);
	_link.topicEverSent = true;
	_link.lastTopicSend = now;

	Bot* bot = &_bot;
	Link* link = &_link;
	SetChannelTopic(*_link.session->cluster, _link.channel,
	                FormatTopic(_bot.config.topicOnline, OnlineNames(_bot).size()),
	                [bot, link](bool ok, const std::string& error) {
		                if (!ok) {
			                LogAsync(*bot, Level::Warn,
			                         "Failed to update the topic of '" + link->label +
			                             "' (does the bot have Manage Channels?): " + error);
			                link->topicDirty.store(true); // retry on a later tick, still rate-limited
		                }
		                link->topicInFlight.store(false);
	                });
}

void PumpTopicUpdates(Bot& _bot) {
	for (auto& link : _bot.links)
		PumpLinkTopic(_bot, *link);
}

// ---------------------------------------------------------------------------------
// Slash command replies (run on D++ threads; they only touch the cached stats)
// ---------------------------------------------------------------------------------

uint32_t TpsColor(double _tps) {
	if (_tps < 0)
		return 0x99AAB5; // not sampled yet
	if (_tps >= 19.0)
		return 0x55FF55;
	if (_tps >= 15.0)
		return 0xFFAA00;
	return 0xFF5555;
}

std::string FormatTps(double _tps) {
	return _tps < 0 ? "n/a" : std::format("{:.2f}", _tps);
}

std::string FormatMspt(double _mspt) {
	return _mspt < 0 ? "n/a" : std::format("{:.2f} ms", _mspt);
}

std::string ServerVersionOrUnknown(const Bot& _bot) {
	return _bot.serverVersion.empty() ? "unknown" : _bot.serverVersion;
}

dpp::message EmbedMessage(const dpp::embed& _embed) {
	dpp::message msg;
	msg.add_embed(_embed);
	msg.set_allowed_mentions(false, false, false, false, {}, {});
	return msg;
}

dpp::message BuildStatusReply(Bot& _bot) {
	const size_t online = OnlineNames(_bot).size();
	const double tps = _bot.tps.load();
	const double mspt = _bot.mspt.load();
	const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - _bot.startedAt);

	dpp::embed embed;
	embed.set_title("Server status")
	    .set_color(TpsColor(tps))
	    .add_field("Players", std::to_string(online), true)
	    .add_field("TPS", FormatTps(tps), true)
	    .add_field("MSPT", FormatMspt(mspt), true)
	    .add_field("Uptime", FormatDuration(uptime), true)
	    .add_field("Server", ServerVersionOrUnknown(_bot), true)
	    .add_field("Bridge", std::string(ADDON_NAME) + " " + ADDON_VERSION, true);
	return EmbedMessage(embed);
}

dpp::message BuildListReply(Bot& _bot) {
	const auto names = OnlineNames(_bot);

	dpp::embed embed;
	embed.set_title(std::format("Players online ({})", names.size())).set_color(names.empty() ? 0x99AAB5 : 0x55FF55);

	if (names.empty()) {
		embed.set_description("No players online.");
	} else {
		std::string body;
		size_t shown = 0;
		for (const std::string& name : names) {
			const std::string line = "• " + EscapeMarkdown(RemoveMinecraftFormatting(name)) + "\n";
			if (body.size() + line.size() > 3800)
				break; // embed descriptions cap at 4096 chars
			body += line;
			++shown;
		}
		if (shown < names.size())
			body += std::format("…and {} more", names.size() - shown);
		embed.set_description(body);
	}
	return EmbedMessage(embed);
}

dpp::message BuildTpsReply(Bot& _bot) {
	const double tps = _bot.tps.load();
	dpp::embed embed;
	embed.set_title("Performance")
	    .set_color(TpsColor(tps))
	    .add_field("TPS", FormatTps(tps), true)
	    .add_field("MSPT", FormatMspt(_bot.mspt.load()), true);
	return EmbedMessage(embed);
}

dpp::message BuildVersionReply(Bot& _bot) {
	dpp::embed embed;
	embed.set_title("Versions")
	    .set_color(0x5865F2)
	    .add_field("Discord bridge", std::string(ADDON_NAME) + " " + ADDON_VERSION, true)
	    .add_field("Server", ServerVersionOrUnknown(_bot), true);
	return EmbedMessage(embed);
}

// ---------------------------------------------------------------------------------
// /execute: lets configured Discord roles/users run server commands. The permission
// check happens here (not only via Discord's own command permissions, which a guild
// admin can override), and the command itself runs on the server thread.
// ---------------------------------------------------------------------------------

bool IsExecuteAuthorized(const Config& _cfg, const dpp::interaction& _interaction) {
	const dpp::snowflake userId = _interaction.get_issuing_user().id;
	if (std::find(_cfg.executeUsers.begin(), _cfg.executeUsers.end(), userId) != _cfg.executeUsers.end())
		return true;

	for (const dpp::snowflake role : _interaction.member.get_roles()) {
		if (std::find(_cfg.executeRoles.begin(), _cfg.executeRoles.end(), role) != _cfg.executeRoles.end())
			return true;
	}
	return false;
}

void HandleExecuteCommand(Bot& _bot, Session& _session, const dpp::slashcommand_t& _event) {
	auto deny = [&](const std::string& _why) { _event.reply(dpp::message(_why).set_flags(dpp::m_ephemeral)); };
	const dpp::interaction& interaction = _event.command;
	const std::string who = std::format("{} ({})", interaction.get_issuing_user().username,
	                                    static_cast<uint64_t>(interaction.get_issuing_user().id));

	if (!_bot.config.ExecuteEnabled())
		return deny("`/execute` is not enabled.");
	if (!FindLinkForChannel(_session, interaction.channel_id))
		return deny("`/execute` can only be used in a bridged channel.");
	if (!IsExecuteAuthorized(_bot.config, interaction)) {
		LogAsync(_bot, Level::Warn, "Discord user " + who + " tried /execute without permission");
		return deny("You don't have permission to use `/execute`.");
	}

	const dpp::command_value param = _event.get_parameter("command");
	const std::string* raw = std::get_if<std::string>(&param);
	std::string command = raw ? Trim(*raw) : std::string{};
	while (!command.empty() && command.front() == '/')
		command.erase(command.begin()); // accept both "stop" and "/stop"
	command = Trim(command);

	if (command.empty())
		return deny("Please provide a command.");
	if (command.size() > EXECUTE_MAX_LENGTH)
		return deny(std::format("Command is too long (max {} characters).", EXECUTE_MAX_LENGTH));
	if (std::any_of(command.begin(), command.end(), [](unsigned char c) { return c < 0x20 || c == 0x7F; }))
		return deny("Commands can't contain control characters or newlines.");

	// Acknowledge now (Discord wants a reply within 3 s); the result is filled in once the
	// server thread has actually run the command.
	_event.thinking(false);
	std::lock_guard lock(_bot.mutex);
	_bot.commands.push(PendingCommand{ _event, std::move(command), who });
}

// Server thread only.
void RunPendingCommands(Bot& _bot, const bp_api* _api) {
	std::queue<PendingCommand> pending;
	{
		std::lock_guard lock(_bot.mutex);
		pending.swap(_bot.commands);
	}

	while (!pending.empty()) {
		PendingCommand cmd = std::move(pending.front());
		pending.pop();

		LogNow(Level::Info, "Discord user " + cmd.user + " ran command: /" + cmd.command);
		// There's no player behind a Discord command, so there is no sender.
		const bool ok = _api->cmd.execute(_api, nullptr, cmd.command.c_str());

		std::string shown = cmd.command;
		std::replace(shown.begin(), shown.end(), '`', '\'');

		dpp::embed embed;
		embed.set_color(ok ? 0x55FF55 : 0xFF5555)
		    .set_description(std::format("{} `/{}`", ok ? "✅ Command executed:" : "❌ The server didn't accept:", shown))
		    .set_footer(dpp::embed_footer().set_text("Run by " + cmd.user));
		cmd.event.edit_original_response(EmbedMessage(embed));
	}
}

// ---------------------------------------------------------------------------------
// Crash reports
// ---------------------------------------------------------------------------------

std::string ReadFileCapped(const std::string& _path, size_t _maxBytes) {
	std::ifstream file(_path, std::ios::binary);
	if (!file)
		return {};
	std::string data(_maxBytes + 1, '\0'); // +1 so "too large" can be detected
	file.read(data.data(), static_cast<std::streamsize>(data.size()));
	data.resize(static_cast<size_t>(file.gcount()));
	return data;
}

// Runs inside the host's crash event. The process is about to die, so this posts the
// report (and the offline topics, if enabled) to every bridged channel and then waits a
// bounded time for Discord.
void SendCrashReport(Bot& _bot, const std::string& _version, const std::string& _logPath, std::string _log) {
	if (_log.empty() && !_logPath.empty())
		_log = ReadFileCapped(_logPath, CRASH_LOG_MAX_BYTES);

	bool truncated = false;
	if (_log.size() > CRASH_LOG_MAX_BYTES) {
		_log = TruncateUtf8(_log, CRASH_LOG_MAX_BYTES);
		truncated = true;
	}

	dpp::embed embed;
	embed.set_title("Server crashed!")
	    .set_color(0xFF5555)
	    .add_field("Server version", _version.empty() ? ServerVersionOrUnknown(_bot) : _version, true)
	    .add_field("Players online", std::to_string(OnlineNames(_bot).size()), true);
	if (!_logPath.empty())
		embed.add_field("Log file", "`" + _logPath + "`", false);

	if (!_log.empty()) {
		// A short preview inline; the whole log is attached.
		std::string excerpt = TruncateUtf8(_log, 900);
		const bool cut = excerpt.size() < _log.size();
		ReplaceAll(excerpt, "```", "'''");
		embed.set_description("```\n" + excerpt + (cut ? "\n…" : "") + "\n```");
		if (truncated)
			embed.set_footer(dpp::embed_footer().set_text("Log was too large and was cut off at 8 MiB"));
	} else {
		embed.set_description("No crash log was provided by the server.");
	}

	// Counts requests still in flight. It is raised before each request goes out, and the
	// waiting loop only starts after all of them were sent.
	auto pending = std::make_shared<std::atomic<int>>(0);
	Bot* bot = &_bot;

	for (auto& linkPtr : _bot.links) {
		Link* link = linkPtr.get();
		if (!CanSend(_bot, *link))
			continue;

		dpp::message msg(link->channel, embed);
		msg.set_allowed_mentions(false, false, false, false, {}, {});
		if (!_log.empty())
			msg.add_file("crash-log.txt", _log, "text/plain");

		pending->fetch_add(1);
		link->session->cluster->message_create(msg, [bot, link, pending](const dpp::confirmation_callback_t& result) {
			SendConfirmCallbackLog(bot, link, "crash report", result);
			pending->fetch_sub(1);
		});

		if (link->topicEnabled) {
			pending->fetch_add(1);
			SetChannelTopic(*link->session->cluster, link->channel, _bot.config.topicOffline,
			                [bot, link, pending](bool ok, const std::string& error) {
				                if (!ok)
					                LogAsync(*bot, Level::Warn,
					                         "Couldn't set the offline topic of '" + link->label +
					                             "' after a crash: " + error);
				                pending->fetch_sub(1);
			                });
		}
	}

	const auto deadline = std::chrono::steady_clock::now() + CRASH_REPORT_WAIT;
	while (pending->load() > 0 && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(25));

	FlushLogs(_bot);
	if (pending->load() > 0)
		LogNow(Level::Warn, "Crash report may not have reached Discord (timed out)");
	else
		LogNow(Level::Info, "Crash report sent to Discord");
}

// ---------------------------------------------------------------------------------
// Bot lifecycle
// ---------------------------------------------------------------------------------

// If the Gateway threads refuse to stop in time we have to abandon them. They execute code
// that lives in this shared object, so make sure the host's dlclose()/FreeLibrary() can't
// unmap it from under them.
void PinSelf() {
#ifdef _WIN32
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
	                   reinterpret_cast<LPCWSTR>(&PinSelf), &self);
#else
	Dl_info info{};
	if (dladdr(reinterpret_cast<void*>(&PinSelf), &info) && info.dli_fname)
		dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE);
#endif
}

// Turns the parsed channel entries into validated links and groups them into one session per
// bot token. A bad entry is skipped with a warning so one typo doesn't take the others down.
void BuildLinks(Bot& _bot, const std::vector<LinkSpec>& _specs) {
	const Config& cfg = _bot.config;

	auto resolveAffix = [](const std::optional<std::string>& _own, const std::string& _fallback,
	                       const std::string& _label, const char* _what) {
		if (!_own)
			return _fallback;
		bool cut = false;
		std::string value = SanitizeAffix(*_own, &cut);
		if (cut)
			LogNow(Level::Warn, std::format("Channel '{}': {} is longer than {} characters and was cut to \"{}\"",
			                                _label, _what, AFFIX_MAX_CHARS, RemoveMinecraftFormatting(value)));
		return value;
	};

	for (size_t i = 0; i < _specs.size(); ++i) {
		const LinkSpec& spec = _specs[i];

		std::string label = RemoveMinecraftFormatting(Trim(spec.label));
		if (label.empty())
			label = std::format("channel{}", i + 1);
		label = TruncateUtf8(label, LABEL_MAX_BYTES);

		const std::string entry = std::format("Channel entry #{} ('{}')", i + 1, label);

		if (EqualsIgnoreCase(label, "id")) {
			LogNow(Level::Error, entry + ": the label \"id\" is reserved for /discord select id; skipped");
			continue;
		}
		if (FindLinkByLabel(_bot, label)) {
			LogNow(Level::Warn, entry + ": another channel already uses this label; skipped");
			continue;
		}

		const dpp::snowflake channel = ParseSnowflake(spec.channelId);
		if (channel == 0) {
			LogNow(Level::Warn, entry + ": channel_id is missing or not a valid snowflake; skipped");
			continue;
		}
		const std::string channelText = std::to_string(static_cast<uint64_t>(channel));
		if (FindLinkByChannelId(_bot, channelText)) {
			LogNow(Level::Warn, entry + ": this channel is already bridged by another entry; skipped");
			continue;
		}

		const std::string token = !spec.botToken.empty() ? spec.botToken : cfg.token;
		if (token.empty()) {
			LogNow(Level::Warn, entry + ": no bot_token, and the global token is empty; skipped");
			continue;
		}

		std::string guildId = !spec.guildId.empty() ? spec.guildId : cfg.guildId;
		if (!guildId.empty() && ParseSnowflake(guildId) == 0) {
			LogNow(Level::Warn, entry + ": guild id is invalid; registering its slash commands globally "
			                            "(can take up to an hour to appear).");
			guildId.clear();
		}

		auto link = std::make_unique<Link>();
		link->label = label;
		link->channel = channel;
		link->channelText = channelText;
		link->guildId = guildId;
		link->prefix = resolveAffix(spec.prefix, cfg.prefix, label, "prefix");
		link->postfix = resolveAffix(spec.postfix, cfg.postfix, label, "postfix");
		link->reactions = spec.reactions.value_or(cfg.reactions);
		link->mentions = spec.mentions.value_or(cfg.mentions);
		link->topicEnabled = spec.topicStatus.value_or(cfg.topicEnabled);

		if (!spec.webhookUrl.empty()) {
			try {
				link->webhook = dpp::webhook(spec.webhookUrl);
				link->hasWebhook = true;
			} catch (const std::exception& e) {
				LogNow(Level::Warn, entry + ": webhook_url is invalid (" + e.what() +
				                        "); player chat will be relayed as the bot instead.");
			}
		}

		Session* session = nullptr;
		for (auto& existing : _bot.sessions) {
			if (existing->token == token) {
				session = existing.get();
				break;
			}
		}
		if (!session) {
			_bot.sessions.push_back(std::make_unique<Session>());
			session = _bot.sessions.back().get();
			session->token = token;
		}
		link->session = session;
		session->links.push_back(link.get());
		_bot.links.push_back(std::move(link));
	}

	// Slash commands are registered per guild only when every channel of a bot names its guild;
	// otherwise the bot registers them globally (which covers all of its guilds).
	for (auto& session : _bot.sessions) {
		bool everyChannelHasGuild = true;
		for (const Link* link : session->links)
			everyChannelHasGuild = everyChannelHasGuild && !link->guildId.empty();
		if (!everyChannelHasGuild)
			continue;
		for (const Link* link : session->links) {
			if (std::find(session->guildIds.begin(), session->guildIds.end(), link->guildId) == session->guildIds.end())
				session->guildIds.push_back(link->guildId);
		}
	}
}

// A webhook URL can silently point at the wrong channel or be stale. Check each one once at
// startup so that's obvious immediately.
void VerifyWebhooks(Bot& _bot, Session& _session) {
	Bot* bot = &_bot;
	for (Link* link : _session.links) {
		if (!link->hasWebhook)
			continue;

		const dpp::snowflake webhookId = link->webhook.id;
		const std::string webhookToken = link->webhook.token;
		_session.cluster->get_webhook_with_token(
		    webhookId, webhookToken, [bot, link](const dpp::confirmation_callback_t& result) {
			    if (result.is_error()) {
				    LogAsync(*bot, Level::Error,
				             "The webhook of channel '" + link->label + "' could not be verified (" +
				                 result.get_error().message +
				                 "); it is likely deleted/regenerated. Player chat will fail to relay there until "
				                 "it's replaced with a current webhook URL.");
				    return;
			    }
			    const dpp::webhook wh = result.get<dpp::webhook>();
			    if (wh.channel_id != link->channel) {
				    LogAsync(*bot, Level::Warn,
				             std::format("The webhook of channel '{}' posts to channel {}, but its channel_id is "
				                         "{}. Player chat will relay to a different channel than /status, /list "
				                         "and join/leave messages.",
				                         link->label, static_cast<uint64_t>(wh.channel_id),
				                         static_cast<uint64_t>(link->channel)));
			    } else {
				    LogAsync(*bot, Level::Info,
				             std::format("Webhook of '{}' verified, chat will relay to channel {}", link->label,
				                         static_cast<uint64_t>(wh.channel_id)));
			    }
		    });
	}
}

void StartBot() {
	auto bot = std::make_unique<Bot>();
	Settings settings;
	const bool haveSettings = LoadSettings(settings);
	bot->config = settings.config;
	if (g_api && g_api->server.getVersion) {
		if (const char* version = g_api->server.getVersion())
			bot->serverVersion = version;
	}

	if (haveSettings)
		BuildLinks(*bot, settings.specs);

	if (bot->links.empty()) {
		LogNow(Level::Warn, std::string("No usable Discord channel is configured. Add one to \"channels\" in ") +
		                        SETTINGS_FILE + " (and set \"token\", or a \"bot_token\" per channel); the Discord "
		                        "bot will not start.");
		g_bot = std::move(bot); // keep it around so the (empty) registry still works
		return;
	}

	Bot* raw = bot.get();
	g_bot = std::move(bot);
	raw->running.store(true);

	size_t started = 0;
	for (auto& sessionPtr : raw->sessions) {
		Session* sess = sessionPtr.get();

		try {
			const uint32_t intents = dpp::i_default_intents | dpp::i_message_content | dpp::i_guild_message_reactions;
			auto cluster = std::make_unique<dpp::cluster>(sess->token, intents);

			// With several bots, say which one a log line is about.
			const std::string logTag = raw->sessions.size() > 1 ? "[" + LabelList(*sess) + "] " : std::string{};

			cluster->on_log([raw, logTag](const dpp::log_t& event) {
				// 10062 = Unknown interaction (acked too late / raced). Noise once we reply properly.
				if (event.message.find("10062") != std::string::npos)
					return;
				if (event.severity >= dpp::ll_error)
					LogAsync(*raw, Level::Error, logTag + event.message);
				else if (event.severity == dpp::ll_warning)
					LogAsync(*raw, Level::Warn, logTag + event.message);
			});

			cluster->on_ready([raw, sess](const dpp::ready_t&) {
				// on_ready also fires after every reconnect; only register once per bot.
				if (sess->commandsRegistered.exchange(true))
					return;
				if (!sess->cluster)
					return;

				const dpp::snowflake me = sess->cluster->me.id;
				// Bulk create replaces the guild/global command set.
				std::vector<dpp::slashcommand> commands{
					dpp::slashcommand("status", "Show server status: players, TPS, MSPT and uptime", me),
					dpp::slashcommand("list", "List online Minecraft players", me),
					dpp::slashcommand("tps", "Show server TPS and MSPT", me),
					dpp::slashcommand("version", "Show the Discord bridge and server versions", me),
				};
				// Only offered when someone is actually allowed to use it.
				if (raw->config.ExecuteEnabled()) {
					commands.push_back(dpp::slashcommand("execute", "Run a server command (moderators only)", me)
					                       .add_option(dpp::command_option(dpp::co_string, "command",
					                                                       "Command to run, without the leading /", true)));
				}

				if (!sess->guildIds.empty()) {
					for (const std::string& guildId : sess->guildIds)
						sess->cluster->guild_bulk_command_create(commands, dpp::snowflake{ guildId });
					LogAsync(*raw, Level::Info, "Registered guild slash commands for " + LabelList(*sess));
				} else {
					sess->cluster->global_bulk_command_create(commands);
					LogAsync(*raw, Level::Info,
					         "Registered global slash commands for " + LabelList(*sess) + " (may take up to an hour)");
				}
			});

			cluster->on_message_create([raw, sess](const dpp::message_create_t& event) {
				if (!raw->running.load())
					return;
				Link* link = FindLinkForChannel(*sess, event.msg.channel_id);
				if (!link)
					return;
				// Skips our own posts too, including webhook-relayed player chat.
				if (event.msg.author.is_bot() || event.msg.webhook_id != 0)
					return;
				if (event.msg.content.empty())
					return;

				InboundMessage chat;
				chat.kind = InboundMessage::Kind::Chat;
				chat.link = link;
				chat.author = AccountName(event.msg.author);
				chat.content = ResolveDiscordMentions(event.msg);

				std::lock_guard lock(raw->mutex);
				raw->inbound.push(std::move(chat));
			});

			cluster->on_message_reaction_add([raw, sess](const dpp::message_reaction_add_t& event) {
				if (!raw->running.load())
					return;
				Link* link = FindLinkForChannel(*sess, event.channel_id);
				if (!link || !link->reactions)
					return;
				if (event.reacting_user.is_bot())
					return;

				InboundMessage reaction;
				reaction.kind = InboundMessage::Kind::Reaction;
				reaction.link = link;
				reaction.author = AccountName(event.reacting_user);
				reaction.content = EmojiLabel(event.reacting_emoji);

				std::lock_guard lock(raw->mutex);
				raw->inbound.push(std::move(reaction));
			});

			cluster->on_slashcommand([raw, sess](const dpp::slashcommand_t& event) {
				if (!raw->running.load())
					return;

				const std::string name = event.command.get_command_name();

				if (name == "status")
					event.reply(BuildStatusReply(*raw));
				else if (name == "list")
					event.reply(BuildListReply(*raw));
				else if (name == "tps")
					event.reply(BuildTpsReply(*raw));
				else if (name == "version")
					event.reply(BuildVersionReply(*raw));
				else if (name == "execute")
					HandleExecuteCommand(*raw, *sess, event);
				else
					event.reply(dpp::message("Unknown command.").set_flags(dpp::m_ephemeral));
			});

			sess->cluster = std::move(cluster);
			sess->cluster->start(dpp::st_return);
			++started;
			LogNow(Level::Info, "Gateway bot started for " + LabelList(*sess));

			VerifyWebhooks(*raw, *sess);
		} catch (const std::exception& e) {
			LogNow(Level::Error, "Failed to start the bot for " + LabelList(*sess) + ": " + e.what());
			sess->cluster.reset();
		}
	}

	if (started == 0)
		raw->running.store(false);
}

void StopBot() {
	if (!g_bot)
		return;

	Bot& bot = *g_bot;
	bot.running.store(false);

	// One shutdown job per bot connection.
	struct ShutdownJob {
		std::unique_ptr<dpp::cluster> cluster;
		std::vector<Link*> links;
	};
	std::vector<ShutdownJob> jobs;
	{
		std::lock_guard lock(bot.mutex);
		for (auto& session : bot.sessions) {
			if (session->cluster)
				jobs.push_back(ShutdownJob{ std::move(session->cluster), session->links });
		}
		while (!bot.inbound.empty())
			bot.inbound.pop();
		while (!bot.commands.empty())
			bot.commands.pop();
	}

	if (jobs.empty()) {
		FlushLogs(bot);
		g_bot.reset();
		return;
	}

	LogNow(Level::Info, "Shutting down...");

	Bot* botPtr = &bot;
	auto remaining = std::make_shared<std::atomic<int>>(static_cast<int>(jobs.size()));

	// Ownership moves into workers so a stuck SSL/event-loop join can't freeze server exit.
	// DPP's cluster::shutdown() joins the engine thread; if that thread is blocked inside
	// OpenSSL (common when Discord HTTP is unhealthy) the join never returns. Each bot gets
	// its own worker so one stuck connection doesn't hold up the others' goodbyes.
	std::vector<std::thread> workers;
	for (ShutdownJob& job : jobs) {
		workers.emplace_back([cluster = std::move(job.cluster), links = std::move(job.links), remaining,
		                      botPtr]() mutable {
			try {
				// Bounded wait so the goodbye and the topic edits can go out before the gateway is
				// torn down. If Discord is slow or rate-limiting us they won't make it.
				std::vector<std::shared_ptr<std::atomic<bool>>> topicFlags;

				dpp::embed goodbye;
				goodbye.set_color(0xFF5555).set_description("Server stopped!");
				for (Link* link : links) {
					auto flag = std::make_shared<std::atomic<bool>>(false);
					topicFlags.push_back(flag);
					dpp::message msg(link->channel, goodbye);
					msg.set_allowed_mentions(false, false, false, false, {}, {});
					cluster->message_create(msg, [botPtr, link, flag](const dpp::confirmation_callback_t& result) {
						SendConfirmCallbackLog(botPtr, link, "stop notice", result);
						flag->store(true);
					});
				}

				for (Link* link : links) {
					if (!link->topicEnabled)
						continue;
					auto flag = std::make_shared<std::atomic<bool>>(false);
					topicFlags.push_back(flag);
					SetChannelTopic(*cluster, link->channel, botPtr->config.topicOffline,
					                [botPtr, link, flag](bool ok, const std::string& error) {
						                if (!ok)
							                LogAsync(*botPtr, Level::Warn,
							                         "Couldn't set the offline topic of '" + link->label + "': " + error);
						                flag->store(true);
					                });
				}

				const auto topicDeadline = std::chrono::steady_clock::now() + TOPIC_SHUTDOWN_WAIT;
				const auto allDone = [&] {
					return std::all_of(topicFlags.begin(), topicFlags.end(), [](const auto& f) { return f->load(); });
				};
				while (!allDone() && std::chrono::steady_clock::now() < topicDeadline)
					std::this_thread::sleep_for(std::chrono::milliseconds(25));
				cluster->shutdown();
				cluster.reset();
			} catch (...) {
			}
			remaining->fetch_sub(1);
		});
	}

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
	while (remaining->load() > 0 && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(50));

	if (remaining->load() == 0) {
		for (std::thread& worker : workers)
			worker.join();
		FlushLogs(bot);
		LogNow(Level::Info, "Shut down");
		g_bot.reset();
	} else {
		LogNow(Level::Warn, "Shutdown timed out; abandoning Gateway threads so the server can exit");
		for (std::thread& worker : workers)
			worker.detach();
		PinSelf();
		// Deliberately leak the Bot: the abandoned threads may still hold pointers to it.
		(void)g_bot.release();
	}
}

// ---------------------------------------------------------------------------------
// /discord command: lets players choose which bridged channel their chat goes to.
//   /discord                      shows where your chat goes
//   /discord list                 lists the channels
//   /discord select <name>        pick a channel by its label (everyone)
//   /discord select id <id>       pick a channel by its Discord channel id (operators)
// Command actions run on the server thread.
// ---------------------------------------------------------------------------------

void CommandReply(const bp_api* _api, const bp_cmd_action_ctx* _ctx, const std::string& _text) {
	_api->cmd.sendActionFeedback(_ctx, _text.c_str());
}

// The player who ran the command, or NULL for the console.
bp_player* CommandPlayer(const bp_api* _api, const bp_cmd_action_ctx* _ctx) {
	bp_entity* entity = _api->cmd.getActionExecutor(_ctx);
	return entity ? _api->entity.toPlayer(entity) : nullptr;
}

std::string PlayerNameOf(const bp_api* _api, bp_player* _player) {
	const char* raw = (_api && _player) ? _api->player.getUsername(_player) : nullptr;
	return raw ? raw : std::string{};
}

// Finds a player's registry entry. The host does not necessarily hand out the same bp_player*
// for one player everywhere (join/chat events vs. a command's executor), so match by pointer
// first and then by name. The caller holds the bot mutex.
PlayerEntry* FindPlayerEntryLocked(Bot& _bot, bp_player* _player, const std::string& _name) {
	for (auto& p : _bot.players) {
		if (p.player == _player)
			return &p;
	}
	if (!_name.empty()) {
		for (auto& p : _bot.players) {
			if (EqualsIgnoreCase(p.name, _name))
				return &p;
		}
	}
	return nullptr;
}

// Server thread only (it calls into the host API).
Link* LinkOfPlayer(Bot& _bot, bp_player* _player) {
	const std::string name = PlayerNameOf(g_api, _player);
	std::lock_guard lock(_bot.mutex);
	PlayerEntry* entry = FindPlayerEntryLocked(_bot, _player, name);
	return entry ? entry->link : nullptr;
}

void CmdDiscordInfo(const bp_api* _api, const bp_cmd_action_ctx* _ctx, void*) {
	if (!g_bot)
		return;
	if (bp_player* player = CommandPlayer(_api, _ctx)) {
		if (const Link* link = LinkOfPlayer(*g_bot, player))
			CommandReply(_api, _ctx, "Your chat is sent to the Discord channel '" + link->label + "'.");
	}
	CommandReply(_api, _ctx, "/discord list - show the channels, /discord select <name> - switch channel");
}

void CmdDiscordList(const bp_api* _api, const bp_cmd_action_ctx* _ctx, void*) {
	if (!g_bot)
		return;
	const Link* current = nullptr;
	if (bp_player* player = CommandPlayer(_api, _ctx))
		current = LinkOfPlayer(*g_bot, player);

	CommandReply(_api, _ctx, "Discord channels (> is where your chat goes):");
	for (const auto& link : g_bot->links)
		CommandReply(_api, _ctx, std::string(link.get() == current ? "> " : "  ") + link->label);
}

void SelectLink(const bp_api* _api, const bp_cmd_action_ctx* _ctx, Link* _link) {
	bp_player* player = CommandPlayer(_api, _ctx);
	if (!player) {
		CommandReply(_api, _ctx, "Only players can choose a Discord channel.");
		return;
	}
	if (!_link) {
		CommandReply(_api, _ctx, "No such Discord channel. Use /discord list to see them.");
		return;
	}

	const std::string name = PlayerNameOf(_api, player);
	bool found = false;
	{
		std::lock_guard lock(g_bot->mutex);
		if (PlayerEntry* entry = FindPlayerEntryLocked(*g_bot, player, name)) {
			entry->link = _link;
			found = true;
		} else if (!name.empty()) {
			// Not registered (e.g. the join was missed): register them now rather than fail.
			g_bot->players.push_back(PlayerEntry{ player, name, g_bot->tick - CHAT_READY_TICKS, _link });
			found = true;
		}
	}
	if (!found) {
		CommandReply(_api, _ctx, "Couldn't change your Discord channel right now.");
		return;
	}
	CommandReply(_api, _ctx, "Your chat is now sent to the Discord channel '" + _link->label + "'.");
}

void CmdDiscordSelectLabel(const bp_api* _api, const bp_cmd_action_ctx* _ctx, void*) {
	if (!g_bot)
		return;
	const char* raw = nullptr;
	if (!_api->cmd.getStringArg(_ctx, "name", &raw) || !raw) {
		CommandReply(_api, _ctx, "Usage: /discord select <name>");
		return;
	}
	const std::string label = raw; // copy before anything else can invalidate it
	SelectLink(_api, _ctx, FindLinkByLabel(*g_bot, label));
}

void CmdDiscordSelectId(const bp_api* _api, const bp_cmd_action_ctx* _ctx, void*) {
	if (!g_bot)
		return;
	const char* raw = nullptr;
	if (!_api->cmd.getStringArg(_ctx, "channel_id", &raw) || !raw) {
		CommandReply(_api, _ctx, "Usage: /discord select id <channel id>");
		return;
	}
	const std::string id = raw;
	SelectLink(_api, _ctx, FindLinkByChannelId(*g_bot, id));
}

void RegisterDiscordCommand(const bp_api* _api) {
	auto& cmd = _api->cmd;

	bp_cmd_node* root = cmd.makeNode("discord", BP_CMD_LITERAL);
	cmd.setDescription(root, "Choose which Discord channel your chat is sent to");
	cmd.setAction(_api, root, CmdDiscordInfo, nullptr);

	bp_cmd_node* list = cmd.makeNode("list", BP_CMD_LITERAL);
	cmd.setDescription(list, "List the Discord channels you can talk through");
	cmd.setAction(_api, list, CmdDiscordList, nullptr);
	cmd.addChild(root, list);

	bp_cmd_node* select = cmd.makeNode("select", BP_CMD_LITERAL);
	cmd.setDescription(select, "Send your chat to another Discord channel");

	// "select id <channel id>" is operator-only. Added before the name argument so the literal
	// is tried first.
	bp_cmd_node* byId = cmd.makeNode("id", BP_CMD_LITERAL);
	cmd.requireOperator(byId);
	bp_cmd_node* idArg = cmd.makeNode("channel_id", BP_CMD_STRING);
	cmd.requireOperator(idArg);
	cmd.setDescription(idArg, "Select a channel by its Discord channel id");
	cmd.setAction(_api, idArg, CmdDiscordSelectId, nullptr);
	cmd.addChild(byId, idArg);
	cmd.addChild(select, byId);

	// The channel label may contain spaces, so it takes the rest of the line.
	bp_cmd_node* nameArg = cmd.makeNode("name", BP_CMD_GREEDY_STRING);
	cmd.setDescription(nameArg, "Select a channel by its label");
	cmd.setAction(_api, nameArg, CmdDiscordSelectLabel, nullptr);
	cmd.addChild(select, nameArg);

	cmd.addChild(root, select);
	cmd.registerCommand(_api, root);
}

// ---------------------------------------------------------------------------------
// Addon events (all invoked on the server thread)
// ---------------------------------------------------------------------------------

void OnAddonLoad(const bp_api* api) {
	g_api = api;
	StartBot();
	if (g_bot && !g_bot->links.empty())
		RegisterDiscordCommand(api);
}

void OnAddonUnload(const bp_api*) {
	StopBot();
	g_api = nullptr;
}

// Fired by the host when the server crashes. Not every crash can be reported (the process may
// be in a bad state), so this is best-effort and never throws.
void OnCrash(const bp_api*, const bp_crash_event* ev) {
	try {
		if (!g_bot || !ev || !g_bot->config.crashReports || g_bot->crashReported)
			return;
		Bot& bot = *g_bot;
		if (!bot.running.load() || bot.links.empty())
			return;
		bot.crashReported = true;

		SendCrashReport(bot, ev->version_string ? ev->version_string : "",
		                ev->crash_log_path ? ev->crash_log_path : "", ev->crash_log ? ev->crash_log : "");
	} catch (...) {
	}
}

void OnPlayerJoin(const bp_api* api, const bp_player_join_event* ev) {
	if (!g_bot)
		return;

	const char* rawName = api->player.getUsername(ev->player);
	const std::string name = rawName ? rawName : "Player";
	// Everyone starts out talking through the first channel in bpa_discord_channels.json.
	Link* defaultLink = g_bot->links.empty() ? nullptr : g_bot->links.front().get();
	size_t online;
	{
		std::lock_guard lock(g_bot->mutex);
		// Never register one player twice, or they'd receive every Discord message twice.
		if (PlayerEntry* existing = FindPlayerEntryLocked(*g_bot, ev->player, name))
			*existing = PlayerEntry{ ev->player, name, g_bot->tick, defaultLink };
		else
			g_bot->players.push_back(PlayerEntry{ ev->player, name, g_bot->tick, defaultLink });
		online = g_bot->players.size();
	}
	MarkTopicsDirty(*g_bot);
	SendPlayerEvent(*g_bot, name, true, online);
}

void OnPlayerLeave(const bp_api* api, const bp_player_leave_event* ev) {
	if (!g_bot)
		return;

	std::string name;
	const std::string leavingName = PlayerNameOf(api, ev->player);
	size_t online;
	{
		std::lock_guard lock(g_bot->mutex);
		if (PlayerEntry* entry = FindPlayerEntryLocked(*g_bot, ev->player, leavingName)) {
			name = entry->name;
			g_bot->players.erase(g_bot->players.begin() + (entry - g_bot->players.data()));
		}
		online = g_bot->players.size();
	}
	MarkTopicsDirty(*g_bot);
	if (name.empty()) {
		const char* rawName = api->player.getUsername(ev->player);
		name = rawName ? rawName : "Player";
	}
	SendPlayerEvent(*g_bot, name, false, online);
}

void OnPlayerChat(const bp_api* api, bp_player_chat_event* ev) {
	if (!g_bot || ev->cancel || !ev->message || ev->message[0] == '\0')
		return;
	// Commands are handled by the server after this event; never leak them to Discord.
	if (ev->message[0] == '/')
		return;

	// Chat goes to the channel this player picked with /discord select.
	Link* link = LinkOfPlayer(*g_bot, ev->player);
	if (!link && !g_bot->links.empty())
		link = g_bot->links.front().get(); // not registered: use the default channel instead of dropping it
	if (!link)
		return;

	const char* name = api->player.getUsername(ev->player);
	SendPlayerChat(*g_bot, *link, name ? name : "Player", ev->message);
}

void OnServerTick(const bp_api* api, const bp_server_tick_event*) {
	if (!g_bot)
		return;
	Bot& bot = *g_bot;

	++bot.tick;
	FlushLogs(bot);

	// Refresh cached stats (host API is server-thread only; slash handlers read the cache).
	if (bot.tick % STATS_REFRESH_TICKS == 1) {
		bot.tps.store(api->server.getTpsAverage(api));
		bot.mspt.store(api->server.getMsptAverage(api));
	}

	RunPendingCommands(bot, api);

	if (!bot.startNoticeSent) {
		bot.startNoticeSent = true;
		SendNotice(bot, "Server started!", 0x55FF55);
		MarkTopicsDirty(bot); // publish the initial "online" topics
	}

	PumpTopicUpdates(bot);

	// Work out who should hear each queued Discord message. With "receive": "selected" only
	// players who currently talk through that channel do.
	struct Delivery {
		InboundMessage message;
		std::vector<bp_player*> recipients;
	};
	std::vector<Delivery> deliveries;
	{
		std::lock_guard lock(bot.mutex);
		while (!bot.inbound.empty()) {
			Delivery delivery;
			delivery.message = std::move(bot.inbound.front());
			bot.inbound.pop();

			for (const auto& p : bot.players) {
				if (bot.tick - p.joinTick < CHAT_READY_TICKS)
					continue;
				if (bot.config.receive == ReceiveMode::Selected && p.link != delivery.message.link)
					continue;
				if (std::find(delivery.recipients.begin(), delivery.recipients.end(), p.player) != delivery.recipients.end())
					continue;
				delivery.recipients.push_back(p.player);
			}
			deliveries.push_back(std::move(delivery));
		}
	}

	for (const Delivery& delivery : deliveries) {
		if (delivery.recipients.empty() || !delivery.message.link)
			continue;
		const Link& link = *delivery.message.link;

		std::vector<std::string> lines;
		if (delivery.message.kind == InboundMessage::Kind::Reaction)
			lines.push_back(FormatReactionLine(delivery.message.author, delivery.message.content, link.prefix, link.postfix));
		else
			lines = FormatDiscordChatLines(delivery.message.author, delivery.message.content, link.prefix, link.postfix);

		for (const std::string& line : lines) {
			for (bp_player* player : delivery.recipients)
				api->player.sendMessage(player, line.c_str());
		}
	}
}

} // namespace

extern "C"
#ifdef _WIN32
    __declspec(dllexport)
#else
    __attribute__((visibility("default")))
#endif
        bp_addon_info bp_addon(const bp_api*) {
	bp_addon_info info{};
	info.id = ADDON_ID;
	info.name = ADDON_NAME;
	info.version = ADDON_VERSION;
	info.min_api_version = ADDON_API_VERSION,
	info.max_api_version = 0,
	info.events.playerJoin = OnPlayerJoin;
	info.events.playerLeave = OnPlayerLeave;
	info.events.playerChat = OnPlayerChat;
	info.events.serverTick = OnServerTick;
	info.events.crash = OnCrash;
	info.events.addonLoad = OnAddonLoad;
	info.events.addonUnload = OnAddonUnload;
	return info;
}