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
#include "playlist/PlaylistStream.hxx"
#include "playlist/SongEnumerator.hxx"
#include "storage/FileInfo.hxx"
#include "storage/StorageInterface.hxx"
#include "fs/Traits.hxx"
#include "fs/AllocatedPath.hxx"
#include "uri/Util.hxx"
#include "Log.hxx"

#include <fmt/format.h>

using std::string_view_literals::operator""sv;

using std::string_view_literals::operator""sv;

inline void
UpdateWalk::UpdatePlaylistFile(Directory &directory,
			       SongEnumerator &contents)
{
	unsigned track = 0;

	while (true) {
		auto song = contents.NextSong();
		if (!song)
			break;

		if (song->GetURI().empty())
			song->SetURI(std::string(directory.GetName()));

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
		}

		db_song->target = is_absolute
			? std::move(db_song->filename)
			/* prepend "../" to relative paths to go from
			   the virtual directory (DEVICE_PLAYLIST) to
			   the containing directory */
			: fmt::format("../{}"sv, db_song->filename);
		db_song->filename = fmt::format("track{:04}", ++track);

		{
			const ScopeDatabaseLock protect;
			directory.AddSong(std::move(db_song));
		}
	}
}

inline bool
UpdateWalk::UpdatePlaylistFile(Directory &parent, std::string_view name,
			       const StorageFileInfo &info,
			       const PlaylistPlugin &plugin) noexcept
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

		UpdatePlaylistFile(*directory, *e);

		if (directory->IsEmpty()) {
			editor.LockDeleteDirectory(directory);
			return false;
		}

		modified = true;
		return true;
	} catch (...) {
		FmtError(update_domain,
			 "Failed to scan playlist {:?}: {}",
			 path, std::current_exception());
		editor.LockDeleteDirectory(directory);
		return false;
	}
}

bool
UpdateWalk::UpdatePlaylistFile(Directory &directory,
			       std::string_view name, std::string_view suffix,
			       const StorageFileInfo &info,
			       bool song_file) noexcept
{
	bool supported = false;
	bool as_directory = false;
	for (const auto &plugin : GetEnabledPlaylistPlugins()) {
		if (!plugin.SupportsSuffix(suffix))
			continue;

		supported = true;
		if (GetPlaylistPluginAsFolder(plugin) &&
		    UpdatePlaylistFile(directory, name, info, plugin)) {
			as_directory = true;
			break;
		}
	}

	if (song_file && !as_directory) {
		const ScopeDatabaseLock protect;
		if (auto *child = directory.FindChild(name);
		    child != nullptr && child->IsPlaylist()) {
			editor.DeleteDirectory(child);
			modified = true;
		}
		modified |= directory.playlists.erase(name);
		return false;
	}

	if (!supported)
		return false;

	PlaylistInfo pi(name, info.mtime);

	const ScopeDatabaseLock protect;
	if (directory.playlists.UpdateOrInsert(std::move(pi)))
		modified = true;

	return true;
}

void
UpdateWalk::PurgeDanglingFromPlaylists(Directory &directory) noexcept
{
	/* recurse */
	for (Directory &child : directory.children)
		PurgeDanglingFromPlaylists(child);

	if (!directory.IsPlaylist())
		/* this check is only for virtual directories
		   representing a playlist file */
		return;

	directory.ForEachSongSafe([&](Song &song){
		if (!song.target.empty() &&
		    !PathTraitsUTF8::IsAbsoluteOrHasScheme(song.target)) {
			Song *target = directory.LookupTargetSong(song.target);
			if (target == nullptr) {
				/* the target does not exist: remove
				   the virtual song */
				editor.DeleteSong(directory, &song);
				modified = true;
			} else {
				/* the target exists: mark it (for
				   option "hide_playlist_targets") */
				target->in_playlist = true;
			}
		}
	});
}
