using Windows.Media.Control;
using Windows.Storage.Streams;

namespace AppleMusicLabs.Loader;

// What Apple Music is playing, read from Windows' media controls (the same panel
// that shows the song over the volume flyout). Ported from apple-music-remote's
// Smtc.cs: title / artist / album plus the cover image, with a short settle loop
// because Windows can announce a new song before its new cover is ready.
internal sealed class NowPlaying
{
    private GlobalSystemMediaTransportControlsSessionManager? _manager;
    private GlobalSystemMediaTransportControlsSession? _session;
    private string _lastKey = "";
    private bool _busy;
    private long _version;

    public string Title { get; private set; } = "";
    public string Artist { get; private set; } = "";
    public string Album { get; private set; } = "";
    public byte[]? Artwork { get; private set; }
    public bool Connected { get; private set; }
    public bool Playing { get; private set; }

    // Raised on the calling (UI) thread when the song, its cover or the play state changes.
    public event Action? Changed;

    public async Task RefreshAsync()
    {
        if (_busy) return;
        _busy = true;
        try
        {
            _manager ??= await GlobalSystemMediaTransportControlsSessionManager.RequestAsync();
            var session = _manager.GetSessions().FirstOrDefault(s =>
                s.SourceAppUserModelId?.Contains("AppleMusic", StringComparison.OrdinalIgnoreCase) == true);
            _session = session;
            if (session is null)
            {
                if (Connected || _lastKey != "")
                {
                    Connected = false;
                    Playing = false;
                    _lastKey = "";
                    Title = Artist = Album = "";
                    Artwork = null;
                    Changed?.Invoke();
                }
                return;
            }

            bool playing = session.GetPlaybackInfo().PlaybackStatus ==
                           GlobalSystemMediaTransportControlsSessionPlaybackStatus.Playing;
            bool changed = !Connected || playing != Playing;
            Connected = true;
            Playing = playing;

            var props = await session.TryGetMediaPropertiesAsync();
            if (props is not null)
            {
                string key = $"{props.Title}\u001f{props.Artist}\u001f{props.AlbumTitle}";
                if (key != _lastKey)
                {
                    _lastKey = key;
                    Title = props.Title ?? "";
                    // Apple Music puts "Artist — Album" in the artist field; split it.
                    string artist = props.Artist ?? "";
                    string album = props.AlbumTitle ?? "";
                    int dash = artist.IndexOf(" — ", StringComparison.Ordinal);
                    if (dash > 0 && album.Length == 0) { album = artist[(dash + 3)..]; artist = artist[..dash]; }
                    else if (dash > 0) artist = artist[..dash];
                    Artist = artist;
                    Album = album;
                    byte[]? previous = Artwork;
                    Artwork = await ReadThumbnailAsync(props.Thumbnail);
                    long version = ++_version;
                    _ = SettleArtworkAsync(session, version, key, previous);
                    changed = true;
                }
            }
            if (changed) Changed?.Invoke();
        }
        catch (Exception error) when (error is System.Runtime.InteropServices.COMException or InvalidOperationException)
        {
            // Media controls unavailable: leave the last state shown.
            System.Diagnostics.Debug.WriteLine("NowPlaying refresh failed: " + error.Message);
        }
        finally
        {
            _busy = false;
        }
    }

    // Playback buttons. Each one refreshes right after so the card and the
    // play / pause icon catch up without waiting for the next poll.
    public Task PreviousAsync() => Command(s => s.TrySkipPreviousAsync().AsTask());
    public Task PlayPauseAsync() => Command(s => s.TryTogglePlayPauseAsync().AsTask());
    public Task NextAsync() => Command(s => s.TrySkipNextAsync().AsTask());

    private async Task Command(Func<GlobalSystemMediaTransportControlsSession, Task<bool>> action)
    {
        try
        {
            if (_session is null) await RefreshAsync();
            if (_session is null) return;
            await action(_session);
            await Task.Delay(150);
            await RefreshAsync();
        }
        catch (Exception error) when (error is System.Runtime.InteropServices.COMException or InvalidOperationException)
        {
            System.Diagnostics.Debug.WriteLine("NowPlaying command failed: " + error.Message);
        }
    }

    private async Task SettleArtworkAsync(GlobalSystemMediaTransportControlsSession session, long version,
        string key, byte[]? previous)
    {
        try
        {
            for (int attempt = 0; attempt < 8; attempt++)
            {
                await Task.Delay(attempt < 3 ? 350 : 900);
                if (version != _version) return;
                var props = await session.TryGetMediaPropertiesAsync();
                if (props is null) continue;
                if ($"{props.Title}\u001f{props.Artist}\u001f{props.AlbumTitle}" != key) return;
                byte[]? fresh = await ReadThumbnailAsync(props.Thumbnail);
                if (fresh is not { Length: > 0 }) continue;
                byte[]? current = Artwork;
                if (current is { Length: > 0 } && fresh.AsSpan().SequenceEqual(current))
                {
                    if (previous is not { Length: > 0 } || !current.AsSpan().SequenceEqual(previous)) return;
                    continue;
                }
                if (version != _version) return;
                Artwork = fresh;
                Changed?.Invoke();
                return;
            }
        }
        catch (Exception error) when (error is System.Runtime.InteropServices.COMException or InvalidOperationException)
        {
            System.Diagnostics.Debug.WriteLine("NowPlaying artwork settle failed: " + error.Message);
        }
    }

    private static async Task<byte[]?> ReadThumbnailAsync(IRandomAccessStreamReference? reference)
    {
        if (reference is null) return null;
        try
        {
            using var stream = await reference.OpenReadAsync();
            ulong size = stream.Size;
            if (size == 0 || size > 8 * 1024 * 1024) return null;
            using var reader = new DataReader(stream);
            await reader.LoadAsync((uint)size);
            var bytes = new byte[(int)size];
            reader.ReadBytes(bytes);
            return bytes;
        }
        catch
        {
            return null;
        }
    }
}
