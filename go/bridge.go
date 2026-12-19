// SPDX-License-Identifier: GPL-3.0-or-later

package main

/*
#include "bridge_types.h"
#include <stdlib.h>
#include <string.h>

static inline void applehp_call_state(AppleHPCallbacks cb, int32_t state, int32_t error_code, const char *message) {
	if (cb.on_state != NULL) {
		cb.on_state(cb.userdata, state, error_code, message);
	}
}

static inline void applehp_call_resize(AppleHPCallbacks cb, int32_t width, int32_t height) {
	if (cb.on_resize != NULL) {
		cb.on_resize(cb.userdata, width, height);
	}
}

static inline void applehp_call_video_format(
	AppleHPCallbacks cb,
	int32_t codec,
	int32_t bands,
	int32_t height,
	int32_t chroma_format,
	int32_t hdr,
	const uint8_t *param_sets,
	int32_t param_sets_size
) {
	if (cb.on_video_format != NULL) {
		cb.on_video_format(cb.userdata, codec, bands, height, chroma_format, hdr, param_sets, param_sets_size);
	}
}

static inline void applehp_call_video_unit(
	AppleHPCallbacks cb,
	const uint8_t *data,
	int32_t size,
	int64_t timestamp,
	int32_t clock_rate,
	int32_t sync,
	int32_t band,
	int32_t bands,
	int64_t frame_id,
	int32_t frame_end,
	int32_t discontinuity
) {
	if (cb.on_video_unit != NULL) {
		cb.on_video_unit(cb.userdata, data, size, timestamp, clock_rate, sync, band, bands, frame_id, frame_end, discontinuity);
	}
}

static inline void applehp_call_clipboard_text(AppleHPCallbacks cb, const char *text, int32_t len) {
	if (cb.on_clipboard_text != NULL) {
		cb.on_clipboard_text(cb.userdata, text, len);
	}
}

static inline void applehp_call_clipboard_png(AppleHPCallbacks cb, const uint8_t *data, int32_t len) {
	if (cb.on_clipboard_png != NULL) {
		cb.on_clipboard_png(cb.userdata, data, len);
	}
}

static inline void applehp_call_cursor(
	AppleHPCallbacks cb,
	int32_t width,
	int32_t height,
	int32_t hotspot_x,
	int32_t hotspot_y,
	const uint8_t *pixels,
	int32_t pixels_len
) {
	if (cb.on_cursor != NULL) {
		cb.on_cursor(cb.userdata, width, height, hotspot_x, hotspot_y, pixels, pixels_len);
	}
}

static inline void applehp_call_cursor_visible(AppleHPCallbacks cb, int32_t visible) {
	if (cb.on_cursor_visible != NULL) {
		cb.on_cursor_visible(cb.userdata, visible);
	}
}

static inline void applehp_call_audio_format(
	AppleHPCallbacks cb,
	uint32_t format_id,
	int32_t sample_rate,
	int32_t channels,
	int32_t frames_per_packet,
	const uint8_t *cookie,
	int32_t cookie_len
) {
	if (cb.on_audio_format != NULL) {
		cb.on_audio_format(cb.userdata, format_id, sample_rate, channels, frames_per_packet, cookie, cookie_len);
	}
}

static inline void applehp_call_audio_packet(AppleHPCallbacks cb, const uint8_t *data, int32_t len) {
	if (cb.on_audio_packet != NULL) {
		cb.on_audio_packet(cb.userdata, data, len);
	}
}

static inline void applehp_call_file_transfer(AppleHPCallbacks cb, const char *name, int32_t error_code, const char *message) {
	if (cb.on_file_transfer != NULL) {
		cb.on_file_transfer(cb.userdata, name, error_code, message);
	}
}

static inline void applehp_call_media_stopped(AppleHPCallbacks cb, int32_t error_code, const char *message) {
	if (cb.on_media_stopped != NULL) {
		cb.on_media_stopped(cb.userdata, error_code, message);
	}
}
*/
import "C"

import (
	"encoding/binary"
	"log"
	"os"
	"runtime/debug"
	"sync"
	"sync/atomic"
	"unsafe"

	"github.com/nekohasekai/open-screen-sharing/libsharing"
)

const (
	// 8-bit 4:2:0 (full and video range).
	pixelFormats420SDR int32 = (1 << 0) | (1 << 1)
	// The same with 4:4:4. Apple AVConference mode 7 selects HEVC 4:4:4 full
	// range from this set.
	pixelFormats444SDR int32 = pixelFormats420SDR | (1 << 3) | (1 << 4)

	// Allow 60 FPS negotiation up to 4K (width * height * 180).
	decoderMaxPixelRate int64 = 3840 * 2160 * 180

	typeUTF8PlainText = "public.utf8-plain-text"
	typePNG           = "public.png"

	// Copied text or an image larger than this stays on the machine it was copied on.
	maximumClipboardBytes = 16 << 20
	// Past this much, a received clipboard is handed back to the system at once.
	largeClipboard = 4 << 20
	// How many unplaced drops are kept waiting for the Mac's folder reply.
	maximumPendingDrops = 16
)

type bridgeSession struct {
	session *libsharing.Session

	// Callbacks hold it for reading, so a slow one (a video frame being
	// decoded) never keeps another (the sound) waiting; closing takes it for
	// writing, and so waits for those under way.
	cbMu      sync.RWMutex
	closed    bool
	callbacks C.AppleHPCallbacks

	supportsVirtualDisplay atomic.Bool

	fbMu  sync.Mutex
	fbPtr unsafe.Pointer

	// The clipboard on its way to the Mac. Compressing it takes a while, so
	// it is sent from a goroutine of its own, and one copied meanwhile
	// replaces the one still waiting; keys wait for it so an immediate paste
	// sees the newly copied content.
	clipMu     sync.Mutex
	clipCond   *sync.Cond
	clipNext   *libsharing.Clipboard
	clipSeq    uint64
	clipSent   uint64
	clipClosed bool
	clipWake   chan struct{}
	done       chan struct{}

	// Files dropped on the Mac, by drag, until it says which folder they
	// landed on.
	dropMu sync.Mutex
	drops  map[int64][]string
}

var (
	sessionsMu   sync.Mutex
	sessions     = make(map[uint64]*bridgeSession)
	nextHandleID atomic.Uint64
)

func lookupSession(handle uint64) *bridgeSession {
	sessionsMu.Lock()
	defer sessionsMu.Unlock()
	return sessions[handle]
}

func (b *bridgeSession) freeBuffers() {
	b.fbMu.Lock()
	if b.fbPtr != nil {
		C.free(b.fbPtr)
		b.fbPtr = nil
	}
	b.fbMu.Unlock()
}

func (b *bridgeSession) OnStateChanged(state int32, errorCode int32, message string) {
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_state != nil {
		cMsg := C.CString(message)
		C.applehp_call_state(b.callbacks, C.int32_t(state), C.int32_t(errorCode), cMsg)
		C.free(unsafe.Pointer(cMsg))
	}
	b.cbMu.RUnlock()

	if state == libsharing.StateDisconnected {
		b.freeBuffers()
	}
}

func (b *bridgeSession) OnServerInfo(info libsharing.ServerInfo) {
	b.supportsVirtualDisplay.Store(info.SupportsVirtualDisplay)
	if !info.SupportsHighPerformance {
		b.cbMu.RLock()
		if !b.closed && b.callbacks.on_media_stopped != nil {
			cMsg := C.CString("Server does not support High Performance mode")
			C.applehp_call_media_stopped(b.callbacks, C.int32_t(libsharing.MediaErrorRefused), cMsg)
			C.free(unsafe.Pointer(cMsg))
		}
		b.cbMu.RUnlock()
	}
}

func (b *bridgeSession) OnServerCertificate(fingerprint string) {}

func (b *bridgeSession) OnFramebufferResize(width int32, height int32) {
	if width <= 0 || height <= 0 {
		return
	}
	stride := int64(width) * 4
	size := stride * int64(height)
	if size <= 0 || size > 256*1024*1024 {
		return
	}

	b.fbMu.Lock()
	if b.fbPtr != nil {
		C.free(b.fbPtr)
		b.fbPtr = nil
	}
	ptr := C.calloc(1, C.size_t(size))
	b.fbPtr = ptr
	b.fbMu.Unlock()

	if ptr != nil && b.session != nil {
		_ = b.session.AttachFramebuffer(int64(uintptr(ptr)), width, height, int32(stride))
	}

	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_resize != nil {
		C.applehp_call_resize(b.callbacks, C.int32_t(width), C.int32_t(height))
	}
	b.cbMu.RUnlock()
}

func (b *bridgeSession) OnFramebufferUpdate(update libsharing.FramebufferUpdate) {}
func (b *bridgeSession) OnCursorPosition(x int32, y int32)                       {}
func (b *bridgeSession) OnDisplays(displays libsharing.DisplayList)              {}

func (b *bridgeSession) OnCursorImage(cursor *libsharing.CursorImage) {
	// A picture without pixels, or with other than four bytes for each, is
	// the plain arrow.
	var width, height int32
	if cursor.Width > 0 && cursor.Height > 0 && int64(len(cursor.Pixels)) == int64(cursor.Width)*int64(cursor.Height)*4 {
		width, height = cursor.Width, cursor.Height
	}
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_cursor != nil {
		if width > 0 {
			C.applehp_call_cursor(b.callbacks, C.int32_t(width), C.int32_t(height),
				C.int32_t(cursor.HotspotX), C.int32_t(cursor.HotspotY),
				(*C.uint8_t)(unsafe.SliceData(cursor.Pixels)), C.int32_t(len(cursor.Pixels)))
		} else {
			C.applehp_call_cursor(b.callbacks, 0, 0, 0, 0, nil, 0)
		}
	}
	b.cbMu.RUnlock()
}

// Text when the Mac copied any, as rich text that carries a picture has it
// too; else the PNG of a copied image. The bytes are the callback's only
// while it runs.
func (b *bridgeSession) OnClipboard(clipboard libsharing.Clipboard) {
	var text, png []byte
	total := 0
	for _, item := range clipboard.Items {
		for _, flavor := range item.Flavors {
			total += len(flavor.Data)
			if flavor.Promise || len(flavor.Data) == 0 {
				continue
			}
			if flavor.Type == typeUTF8PlainText && text == nil {
				text = flavor.Data
			} else if flavor.Type == typePNG && png == nil {
				png = flavor.Data
			}
		}
	}

	b.cbMu.RLock()
	if !b.closed {
		if text != nil {
			if b.callbacks.on_clipboard_text != nil {
				C.applehp_call_clipboard_text(b.callbacks, (*C.char)(unsafe.Pointer(unsafe.SliceData(text))), C.int32_t(len(text)))
			}
		} else if png != nil && b.callbacks.on_clipboard_png != nil {
			if len(png) > maximumClipboardBytes {
				log.Printf("applehp: the Mac's copied image of %d bytes is over the %d the clipboard shares", len(png), maximumClipboardBytes)
			} else {
				C.applehp_call_clipboard_png(b.callbacks, (*C.uint8_t)(unsafe.SliceData(png)), C.int32_t(len(png)))
			}
		}
	}
	b.cbMu.RUnlock()

	if total > largeClipboard {
		debug.FreeOSMemory()
	}
}

func (b *bridgeSession) OnClipboardProblem(kind int32, message string)      {}
func (b *bridgeSession) OnBell()                                            {}
func (b *bridgeSession) OnKeyboardSource(sourceID string, secureInput bool) {}

func (b *bridgeSession) OnStatus(status int32) {
	if status != libsharing.StatusPointerHidden && status != libsharing.StatusPointerShown {
		return
	}
	var visible C.int32_t
	if status == libsharing.StatusPointerShown {
		visible = 1
	}
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_cursor_visible != nil {
		C.applehp_call_cursor_visible(b.callbacks, visible)
	}
	b.cbMu.RUnlock()
}

func (b *bridgeSession) OnPrompt(prompt libsharing.Prompt) {
	if b.session == nil {
		return
	}
	choice := libsharing.SessionChoiceCancel
	if prompt.AllowsShareConsole {
		choice = libsharing.SessionChoiceShareConsole
	} else if prompt.AllowsOwnSession {
		choice = libsharing.SessionChoiceOwnSession
	}
	_ = b.session.AnswerPrompt(prompt.PromptID, choice)
}

func (b *bridgeSession) OnVideoFormat(format libsharing.VideoFormat) {
	total := 0
	for _, ps := range format.ParameterSets {
		if len(ps) > 0 {
			total += 4 + len(ps)
		}
	}

	var cBuf unsafe.Pointer
	if total > 0 {
		packed := make([]byte, total)
		off := 0
		for _, ps := range format.ParameterSets {
			if len(ps) == 0 {
				continue
			}
			binary.BigEndian.PutUint32(packed[off:], uint32(len(ps)))
			copy(packed[off+4:], ps)
			off += 4 + len(ps)
		}
		cBuf = C.CBytes(packed)
		defer C.free(cBuf)
	}

	var hdrInt int32
	if format.HDR {
		hdrInt = 1
	}

	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_video_format != nil {
		C.applehp_call_video_format(
			b.callbacks,
			C.int32_t(format.Codec),
			C.int32_t(format.Bands),
			C.int32_t(format.Height),
			C.int32_t(format.ChromaFormat),
			C.int32_t(hdrInt),
			(*C.uint8_t)(cBuf),
			C.int32_t(total),
		)
	}
	b.cbMu.RUnlock()
}

// The unit's bytes are the callback's only while it runs.
func (b *bridgeSession) OnVideoAccessUnit(unit libsharing.VideoAccessUnit) {
	n := len(unit.Data)
	if n == 0 {
		return
	}

	var syncInt, frameEndInt, discInt int32
	if unit.Sync {
		syncInt = 1
	}
	if unit.FrameEnd {
		frameEndInt = 1
	}
	if unit.Discontinuity {
		discInt = 1
	}

	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_video_unit != nil {
		C.applehp_call_video_unit(
			b.callbacks,
			(*C.uint8_t)(unsafe.SliceData(unit.Data)),
			C.int32_t(n),
			C.int64_t(unit.Timestamp),
			C.int32_t(unit.ClockRate),
			C.int32_t(syncInt),
			C.int32_t(unit.Band),
			C.int32_t(unit.Bands),
			C.int64_t(unit.FrameID),
			C.int32_t(frameEndInt),
			C.int32_t(discInt),
		)
	}
	b.cbMu.RUnlock()
}

func (b *bridgeSession) OnAudioFormat(format libsharing.AudioFormat) {
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_audio_format != nil {
		C.applehp_call_audio_format(
			b.callbacks,
			C.uint32_t(format.FormatID),
			C.int32_t(format.SampleRate),
			C.int32_t(format.Channels),
			C.int32_t(format.FramesPerPacket),
			(*C.uint8_t)(unsafe.SliceData(format.MagicCookie)),
			C.int32_t(len(format.MagicCookie)),
		)
	}
	b.cbMu.RUnlock()
}

func (b *bridgeSession) OnAudioPacket(packet libsharing.AudioPacket) {
	if len(packet.Data) == 0 {
		return
	}
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_audio_packet != nil {
		C.applehp_call_audio_packet(b.callbacks, (*C.uint8_t)(unsafe.SliceData(packet.Data)), C.int32_t(len(packet.Data)))
	}
	b.cbMu.RUnlock()
}

func (b *bridgeSession) OnMicrophoneOpened(format libsharing.AudioFormat)                  {}
func (b *bridgeSession) OnMicrophoneClosed()                                               {}
func (b *bridgeSession) OnFileTransferProgress(transferID int64, transferred, total int64) {}
func (b *bridgeSession) OnRemoteDrag(drag *libsharing.RemoteDrag)                          {}
func (b *bridgeSession) OnDeviceInfo(model, deviceColor, enclosureColor string)            {}

func (b *bridgeSession) OnFileTransferFinished(transferID int64, name string, errorCode int32, message string) {
	b.reportTransfer(name, errorCode, message)
}

func (b *bridgeSession) reportTransfer(name string, errorCode int32, message string) {
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_file_transfer != nil {
		cName, cMsg := C.CString(name), C.CString(message)
		C.applehp_call_file_transfer(b.callbacks, cName, C.int32_t(errorCode), cMsg)
		C.free(unsafe.Pointer(cName))
		C.free(unsafe.Pointer(cMsg))
	}
	b.cbMu.RUnlock()
}

// The Mac names the folder a drop landed on; the files dropped go there.
func (b *bridgeSession) OnDropDestination(dragID int64, path string) {
	b.dropMu.Lock()
	paths := b.drops[dragID]
	delete(b.drops, dragID)
	b.dropMu.Unlock()
	b.upload(paths, path)
}

// Reading a folder to send takes a while, so that never happens on the
// caller's goroutine.
func (b *bridgeSession) upload(paths []string, folder string) {
	if len(paths) == 0 {
		return
	}
	go func() {
		for _, path := range paths {
			if _, err := b.session.UploadFile(path, folder); err != nil {
				b.reportTransfer(path, libsharing.FileErrorFailed, err.Error())
			}
		}
	}()
}

// Sends the clipboards handed to setClipboard(), one at a time, until the
// session is destroyed.
func (b *bridgeSession) sendClipboards() {
	defer func() {
		b.clipMu.Lock()
		b.clipClosed = true
		b.clipCond.Broadcast()
		b.clipMu.Unlock()
	}()
	for {
		select {
		case <-b.done:
			return
		case <-b.clipWake:
		}
		for {
			b.clipMu.Lock()
			next := b.clipNext
			seq := b.clipSeq
			b.clipNext = nil
			b.clipMu.Unlock()
			if next == nil {
				break
			}
			if err := b.session.SetClipboard(*next); err != nil {
				log.Printf("applehp: the clipboard was not sent to the Mac: %v", err)
			}
			b.clipMu.Lock()
			if seq > b.clipSent {
				b.clipSent = seq
			}
			b.clipCond.Broadcast()
			b.clipMu.Unlock()
		}
	}
}

func (b *bridgeSession) setClipboard(flavor string, data []byte) {
	clipboard := &libsharing.Clipboard{Items: []libsharing.ClipboardItem{{
		Flavors: []libsharing.ClipboardFlavor{{Type: flavor, Data: data}},
	}}}
	b.clipMu.Lock()
	b.clipNext = clipboard
	b.clipSeq++
	b.clipMu.Unlock()
	select {
	case b.clipWake <- struct{}{}:
	default:
	}
}

func (b *bridgeSession) awaitClipboard() {
	b.clipMu.Lock()
	target := b.clipSeq
	for !b.clipClosed && b.clipSent < target {
		b.clipCond.Wait()
	}
	b.clipMu.Unlock()
}

func (b *bridgeSession) OnMediaStopped(errorCode int32, message string) {
	b.cbMu.RLock()
	if !b.closed && b.callbacks.on_media_stopped != nil {
		cMsg := C.CString(message)
		C.applehp_call_media_stopped(b.callbacks, C.int32_t(errorCode), cMsg)
		C.free(unsafe.Pointer(cMsg))
	}
	b.cbMu.RUnlock()
}

func writeErr(errBuf *C.char, errBufLen C.int32_t, err error) {
	if errBuf == nil || errBufLen <= 0 || err == nil {
		return
	}
	msg := err.Error()
	dst := unsafe.Slice((*byte)(unsafe.Pointer(errBuf)), int(errBufLen))
	n := copy(dst[:len(dst)-1], msg)
	dst[n] = 0
}

//export applehp_session_create
func applehp_session_create(
	host *C.applehp_cchar_t,
	port C.int32_t,
	username *C.applehp_cchar_t,
	password *C.applehp_cchar_t,
	initWidth C.int32_t,
	initHeight C.int32_t,
	initDensity C.double,
	maxWidth C.int32_t,
	maxHeight C.int32_t,
	prefer444 C.int32_t,
	callbacks C.AppleHPCallbacks,
	errBuf *C.char,
	errBufLen C.int32_t,
) C.uint64_t {
	if host == nil {
		return 0
	}
	opts := libsharing.NewSessionOptions()
	opts.Protocol = libsharing.ProtocolRFB
	opts.Platform = libsharing.PlatformMac
	opts.Host = C.GoString((*C.char)(unsafe.Pointer(host)))
	if port > 0 {
		opts.Port = int32(port)
	}
	if username != nil {
		opts.Username = C.GoString((*C.char)(unsafe.Pointer(username)))
	}
	if password != nil {
		opts.Password = C.GoString((*C.char)(unsafe.Pointer(password)))
	}
	opts.LoginType = libsharing.LoginAccount
	opts.Mode = libsharing.ModeControl
	opts.Quality = libsharing.QualityAdaptive
	opts.SharedClipboard = callbacks.on_clipboard_text != nil || callbacks.on_clipboard_png != nil
	opts.Audio = callbacks.on_audio_packet != nil
	opts.Microphone = false
	opts.AllowUnverifiedLogin = true
	opts.DecoderMaxPixelRate = decoderMaxPixelRate
	opts.KeepAlive = true
	if opts.Username != "" {
		opts.ClientName = opts.Username
	} else {
		opts.ClientName = "Remmina"
	}

	b := &bridgeSession{
		callbacks: callbacks,
		clipWake:  make(chan struct{}, 1),
		done:      make(chan struct{}),
		drops:     make(map[int64][]string),
	}
	b.clipCond = sync.NewCond(&b.clipMu)

	sess, err := libsharing.NewSession(opts, b)
	if err != nil {
		writeErr(errBuf, errBufLen, err)
		return 0
	}
	b.session = sess

	if initWidth > 0 && initHeight > 0 && (initDensity == 1 || initDensity == 2) {
		_ = sess.SetVirtualDisplay(int32(initWidth), int32(initHeight), float64(initDensity), int32(maxWidth), int32(maxHeight))
	}

	hpOpts := libsharing.NewHighPerformanceOptions()
	hpOpts.SupportedCodecs = libsharing.DecoderCodecHEVC
	// 4:4:4 is asked for only where it is decoded on the GPU, as the caller
	// found, or when forced: decoded on the CPU it costs more than it shows.
	hpOpts.PixelFormats = pixelFormats420SDR
	if prefer444 != 0 || os.Getenv("APPLEHP_FORCE_444") == "1" {
		hpOpts.PixelFormats = pixelFormats444SDR
	}
	hpOpts.Audio = opts.Audio
	hpOpts.Bands = 1
	hpOpts.VideoMode = libsharing.VideoModeRemoteDesktop
	hpOpts.ImmediatePlayout = true

	if err := sess.StartHighPerformance(hpOpts); err != nil {
		writeErr(errBuf, errBufLen, err)
		return 0
	}

	if err := sess.Connect(); err != nil {
		writeErr(errBuf, errBufLen, err)
		return 0
	}

	go b.sendClipboards()

	id := nextHandleID.Add(1)
	sessionsMu.Lock()
	sessions[id] = b
	sessionsMu.Unlock()
	return C.uint64_t(id)
}

//export applehp_set_virtual_display
func applehp_set_virtual_display(
	handle C.uint64_t,
	width C.int32_t,
	height C.int32_t,
	density C.double,
	maxWidth C.int32_t,
	maxHeight C.int32_t,
) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	if !b.supportsVirtualDisplay.Load() {
		return 0
	}
	if err := b.session.SetVirtualDisplay(int32(width), int32(height), float64(density), int32(maxWidth), int32(maxHeight)); err != nil {
		return -1
	}
	return 0
}

//export applehp_session_destroy
func applehp_session_destroy(handle C.uint64_t) {
	sessionsMu.Lock()
	b, ok := sessions[uint64(handle)]
	if ok {
		delete(sessions, uint64(handle))
	}
	sessionsMu.Unlock()
	if !ok || b == nil {
		return
	}

	b.cbMu.Lock()
	b.closed = true
	b.callbacks = C.AppleHPCallbacks{}
	b.cbMu.Unlock()
	b.clipMu.Lock()
	b.clipClosed = true
	b.clipCond.Broadcast()
	b.clipMu.Unlock()
	close(b.done)

	if b.session != nil {
		b.session.Abort()
	}
}

//export applehp_send_pointer
func applehp_send_pointer(handle C.uint64_t, x C.int32_t, y C.int32_t, buttons C.int32_t, clickCount C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	if err := b.session.SendPointer(int32(x), int32(y), int32(buttons), int32(clickCount)); err != nil {
		return -1
	}
	return 0
}

//export applehp_send_scroll
func applehp_send_scroll(handle C.uint64_t, x C.int32_t, y C.int32_t, deltaX C.double, deltaY C.double) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	if err := b.session.SendScroll(int32(x), int32(y), float64(deltaX), float64(deltaY)); err != nil {
		return -1
	}
	return 0
}

//export applehp_send_key
func applehp_send_key(handle C.uint64_t, keysym C.int32_t, down C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	b.awaitClipboard()
	if err := b.session.SendKey(int32(keysym), down != 0); err != nil {
		return -1
	}
	return 0
}

//export applehp_send_keycode
func applehp_send_keycode(handle C.uint64_t, keycode C.int32_t, keyboardType C.int32_t, keysym C.int32_t, down C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	b.awaitClipboard()
	if err := b.session.SendKeyCode(int32(keycode), int32(keyboardType), int32(keysym), down != 0); err != nil {
		return -1
	}
	return 0
}

// The text and the image below go to the Mac in the order they were copied,
// from a goroutine of the bridge's own: the caller never waits for one.

//export applehp_send_clipboard_text
func applehp_send_clipboard_text(handle C.uint64_t, text *C.applehp_cchar_t, length C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil || text == nil || length < 0 {
		return -1
	}
	if length > maximumClipboardBytes {
		log.Printf("applehp: copied text of %d bytes is over the %d the clipboard shares", int(length), maximumClipboardBytes)
		return -1
	}
	b.setClipboard(typeUTF8PlainText, C.GoBytes(unsafe.Pointer(text), C.int(length)))
	return 0
}

//export applehp_send_clipboard_png
func applehp_send_clipboard_png(handle C.uint64_t, data *C.applehp_cuint8_t, length C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil || data == nil || length <= 0 {
		return -1
	}
	if length > maximumClipboardBytes {
		log.Printf("applehp: a copied image of %d bytes is over the %d the clipboard shares", int(length), maximumClipboardBytes)
		return -1
	}
	b.setClipboard(typePNG, C.GoBytes(unsafe.Pointer(data), C.int(length)))
	return 0
}

func goStrings(array **C.applehp_cchar_t, count C.int32_t) []string {
	if array == nil || count <= 0 {
		return nil
	}
	strings := make([]string, 0, int(count))
	for _, item := range unsafe.Slice(array, int(count)) {
		if item != nil {
			strings = append(strings, C.GoString((*C.char)(unsafe.Pointer(item))))
		}
	}
	return strings
}

// Dragging files onto the Mac. applehp_drag_begin() tells it the names of
// the files that entered the view, and returns the drag's id, or 0 when the
// Mac takes no drags. Until the drop, the Mac's drag follows the pointer sent
// with the left button held; releasing the button drops the files there.
// Before that release, applehp_drop_files() hands in their paths, which are
// sent once the Mac has said which folder the drop landed on (it says nothing
// when the window under the pointer refuses the drop). With an id of 0 the
// files go to the Desktop. applehp_drag_cancel() is for files that left the
// view instead; the button is released after it.

//export applehp_drag_begin
func applehp_drag_begin(handle C.uint64_t, names **C.applehp_cchar_t, count C.int32_t) C.int64_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return 0
	}
	id, err := b.session.StartDrop(goStrings(names, count))
	if err != nil {
		return 0
	}
	return C.int64_t(id)
}

//export applehp_drag_cancel
func applehp_drag_cancel(handle C.uint64_t, dragID C.int64_t) {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil || dragID == 0 {
		return
	}
	b.dropMu.Lock()
	delete(b.drops, int64(dragID))
	b.dropMu.Unlock()
	_ = b.session.CancelDrag(int64(dragID))
}

//export applehp_drop_files
func applehp_drop_files(handle C.uint64_t, dragID C.int64_t, paths **C.applehp_cchar_t, count C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	files := goStrings(paths, count)
	if dragID == 0 {
		b.upload(files, "")
		return 0
	}
	b.dropMu.Lock()
	for len(b.drops) >= maximumPendingDrops {
		var oldest int64
		first := true
		for id := range b.drops {
			if first || id < oldest {
				oldest, first = id, false
			}
		}
		delete(b.drops, oldest)
	}
	b.drops[int64(dragID)] = files
	b.dropMu.Unlock()
	return 0
}

//export applehp_request_keyframe
func applehp_request_keyframe(handle C.uint64_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil {
		return -1
	}
	if err := b.session.RequestKeyframe(); err != nil {
		return -1
	}
	return 0
}

func main() {}
