// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright The Music Player Daemon Project

#include "Walk.hxx"
#include "UpdateDomain.hxx"
#include "db/DatabaseLock.hxx"
#include "db/PlaylistVector.hxx"
#include "db/plugins/simple/Directory.hxx"
#include "db/plugins/simple/Song.hxx"
#include "lib/fmt/ExceptionFormatter.hxx"
#include "song/DetachedSong.hxx"
#include "input/InputStream.hxx"
#include "input/WaitReady.hxx"
#include "playlist/PlaylistPlugin.hxx"
#include "playlist/PlaylistRegistry.hxx"
#include "playlist/SongEnumerator.hxx"
#include "storage/FileInfo.hxx"
#include "storage/StorageInterface.hxx"
#include "fs/Traits.hxx"
#include "fs/AllocatedPath.hxx"
#include "uri/Util.hxx"
#include "util/StringCompare.hxx"
#include "Log.hxx"

#include <fmt/format.h>

using std::string_view_literals::operator""sv;

inline bool
UpdateWalk::UpdatePlaylistFile(Directory &directory,
			       SongEnumerator &contents, const Song *source)
{
	const bool cue = StringEndsWithIgnoreCase(directory.GetName(), ".cue"sv);
	unsigned track = 0;

	while (true) {
		auto song = contents.NextSong();
		if (!song)
			break;

		if (source != nullptr) {
			/* The tag's FILE may still name the original CD image.
			   Native FLAC cues don't supply a URI at all. */
			song->SetURI(source->filename);
			const auto start = song->GetStartTime();
			const auto end = song->GetEndTime();
			const auto duration = source->tag.duration;
			if ((track > 0 && start <= directory.songs.back().start_time) ||
			    (end.IsPositive() && end <= start) ||
			    (duration.IsPositive() && start >= SongTime(duration))) {
				FmtWarning(update_domain, "Invalid embedded CUE range in {} at track {}",
					   directory.GetPath(), track + 1);
				return false;
			}
		} else if (song->GetURI().empty())
			continue;

		auto db_song = std::make_unique<Song>(std::move(*song),
						      directory);
		const bool is_absolute =
			PathTraitsUTF8::IsAbsoluteOrHasScheme(db_song->filename);
		/* only leading ".." segments are resolved within
		   the database (Directory::LookupTargetSong(),
		   uri_apply_relative()); others would be passed to
		   the filesystem, escaping the music directory;
		   "directory" is the virtual directory, and its
		   parent is the one containing the playlist */
		if (!is_absolute &&
		    !UriIsRelativePathWithinDepth(db_song->filename,
						  GetDepth(directory) - 1))
			continue;

		if (PathTraitsUTF8::IsAbsolute(db_song->filename)) {
			/* absolute local paths are allowed only if
			   they are inside the storage, or else the
			   playlist would make MPD open arbitrary
			   files */
			const auto relative = storage.MapToRelativeUTF8(db_song->filename);
			if (relative.data() == nullptr ||
			    !UriIsCanonicalRelativePath(relative))
				continue;

			/* Resolve local CUE entries through the same database
			   target path as relative entries. */
			if (cue) {
				for (unsigned i = GetDepth(directory); i > 0; --i)
					db_song->target += "../";
				db_song->target += relative;
			} else
				db_song->target = std::move(db_song->filename);
		} else if (is_absolute)
			db_song->target = std::move(db_song->filename);
		else
			db_song->target = fmt::format("../{}"sv, db_song->filename);

		if (cue && track > 0) {
			const auto &previous = directory.songs.back();
			if (previous.target == db_song->target &&
			    previous.start_time >= db_song->start_time) {
				FmtWarning(update_domain, "Non-increasing CUE index in {} at track {}",
					   directory.GetPath(), track + 1);
				return false;
			}
		}

		db_song->filename = fmt::format("track{:04}", ++track);

		{
			const ScopeDatabaseLock protect;
			directory.AddSong(std::move(db_song));
		}
	}

	return track != 0;
}

inline bool
UpdateWalk::UpdatePlaylistFile(Directory &parent, std::string_view name,
			       const StorageFileInfo &info,
			       const PlaylistPlugin &plugin, const Song *source)
{
	assert(plugin.open_stream || plugin.open_uri);

	Directory *directory;
	{
		const ScopeDatabaseLock protect;
		if (auto *existing = parent.FindChild(name);
		    existing != nullptr && !existing->IsPlaylist())
			return false;

		directory = MakeVirtualDirectoryIfModified(parent, name, info,
						  DEVICE_PLAYLIST);
	}
	if (directory == nullptr)
		/* not modified */
		return true;

	const char *const path = directory->GetPath();

	FmtDebug(update_domain, "scanning playlist {:?}", path);

	try {
		Mutex mutex;
		std::unique_ptr<SongEnumerator> e;
		if (plugin.open_stream != nullptr) {
			auto is = storage.OpenFile(path, mutex);
			LockWaitReady(*is);
			e = plugin.open_stream(std::move(is));
		}

		if (!e && plugin.open_uri != nullptr) {
			const auto path_fs = storage.MapFS(path);
			if (!path_fs.IsNull())
				e = plugin.open_uri(path_fs.ToUTF8(), mutex);
		}
		if (!e) {
			/* unsupported URI? roll back.. */
			editor.LockDeleteDirectory(directory);
			return false;
		}

		if (!UpdatePlaylistFile(*directory, *e, source)) {
			editor.LockDeleteDirectory(directory);
			return false;
		}

		modified = true;
		return true;
	} catch (...) {
		editor.LockDeleteDirectory(directory);
		throw;
	}
}

/* Stable bits stored with the song.  A config change invalidates both
   positive and negative results, independently of the plugin build order. */
static unsigned
CueReader(const PlaylistPlugin &plugin) noexcept
{
	if (plugin.name == "embcue"sv)
		return 1;
	if (plugin.name == "flac"sv)
		return 2;

	return 0;
}

bool
UpdateWalk::UpdatePlaylistFile(Directory &directory,
			       std::string_view name, std::string_view suffix,
			       const StorageFileInfo &info,
			       Song *source) noexcept
try {
	unsigned readers = 0;
	if (source != nullptr) {
		for (const auto &plugin : GetEnabledPlaylistPlugins())
			if (plugin.SupportsSuffix(suffix) && GetPlaylistPluginAsFolder(plugin))
				readers |= CueReader(plugin);

		const ScopeDatabaseLock protect;
		auto *child = directory.FindChild(name);
		if (child != nullptr && !child->IsPlaylist())
			return false;

		if (child == nullptr && readers == source->cue_scan && !walk_discard)
			return false; // cached absence

		if (child != nullptr && readers != 0 &&
		    readers == source->cue_scan && !walk_discard) {
			child->mark = true;
			modified |= directory.playlists.UpdateOrInsert(PlaylistInfo{name, child->mtime});
			return true;
		}

		/* The old directory may be from a different plugin even
		   when the file's mtime hasn't changed. */
		if (child != nullptr) {
			editor.DeleteDirectory(child);
			modified = true;
		}
		modified |= directory.playlists.erase(name);
		modified |= source->cue_scan != 0;
		source->cue_scan = 0;
		if (readers == 0)
			return false;
	}

	bool supported = false;
	bool as_directory = false;
	for (const auto &plugin : GetEnabledPlaylistPlugins()) {
		if (!plugin.SupportsSuffix(suffix) ||
		    (source != nullptr && !(readers & CueReader(plugin))))
			continue;

		supported = true;
		if (GetPlaylistPluginAsFolder(plugin) &&
		    UpdatePlaylistFile(directory, name, info, plugin, source)) {
			as_directory = true;
			break;
		}
	}

	const ScopeDatabaseLock protect;
	if (source != nullptr) {
		source->cue_scan = readers;
		modified = true;
		if (!as_directory)
			return false;
	}

	if (!supported)
		return false;

	modified |= directory.playlists.UpdateOrInsert(PlaylistInfo{name, info.mtime});
	return true;
} catch (...) {
	FmtError(update_domain, "Failed to scan playlist {}/{}: {}",
		 directory.GetPath(), name, std::current_exception());
	return false;
}
