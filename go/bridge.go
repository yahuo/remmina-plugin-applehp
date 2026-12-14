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

static inline void applehp_call_media_stopped(AppleHPCallbacks cb, int32_t error_code, const char *message) {
	if (cb.on_media_stopped != NULL) {
		cb.on_media_stopped(cb.userdata, error_code, message);
	}
}
*/
import "C"

import (
	"encoding/binary"
	"sync"
	"sync/atomic"
	"unsafe"

	"github.com/nekohasekai/open-screen-sharing/libsharing"
)

const (
	// 8-bit 4:2:0 + 4:4:4 (full and video range). Apple AVConference mode 7
	// selects HEVC 4:4:4 full range from this set.
	pixelFormats444SDR int32 = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4)

	// Allow 60 FPS negotiation up to 4K (width * height * 180).
	decoderMaxPixelRate int64 = 3840 * 2160 * 180

	typeUTF8PlainText = "public.utf8-plain-text"
)

type bridgeSession struct {
	session *libsharing.Session

	cbMu      sync.Mutex
	closed    bool
	callbacks C.AppleHPCallbacks

	supportsVirtualDisplay atomic.Bool

	fbMu  sync.Mutex
	fbPtr unsafe.Pointer

	unitMu     sync.Mutex
	unitBuf    unsafe.Pointer
	unitBufCap int
	unitFreed  bool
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

	b.unitMu.Lock()
	b.unitFreed = true
	if b.unitBuf != nil {
		C.free(b.unitBuf)
		b.unitBuf = nil
		b.unitBufCap = 0
	}
	b.unitMu.Unlock()
}

func (b *bridgeSession) OnStateChanged(state int32, errorCode int32, message string) {
	b.cbMu.Lock()
	if !b.closed && b.callbacks.on_state != nil {
		cMsg := C.CString(message)
		C.applehp_call_state(b.callbacks, C.int32_t(state), C.int32_t(errorCode), cMsg)
		C.free(unsafe.Pointer(cMsg))
	}
	b.cbMu.Unlock()

	if state == libsharing.StateDisconnected {
		b.freeBuffers()
	}
}

func (b *bridgeSession) OnServerInfo(info libsharing.ServerInfo) {
	b.supportsVirtualDisplay.Store(info.SupportsVirtualDisplay)
	if !info.SupportsHighPerformance {
		b.cbMu.Lock()
		if !b.closed && b.callbacks.on_media_stopped != nil {
			cMsg := C.CString("Server does not support High Performance mode")
			C.applehp_call_media_stopped(b.callbacks, C.int32_t(libsharing.MediaErrorRefused), cMsg)
			C.free(unsafe.Pointer(cMsg))
		}
		b.cbMu.Unlock()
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

	b.cbMu.Lock()
	if !b.closed && b.callbacks.on_resize != nil {
		C.applehp_call_resize(b.callbacks, C.int32_t(width), C.int32_t(height))
	}
	b.cbMu.Unlock()
}

func (b *bridgeSession) OnFramebufferUpdate(update libsharing.FramebufferUpdate) {}
func (b *bridgeSession) OnCursorImage(cursor *libsharing.CursorImage)            {}
func (b *bridgeSession) OnCursorPosition(x int32, y int32)                       {}
func (b *bridgeSession) OnDisplays(displays libsharing.DisplayList)              {}
func (b *bridgeSession) OnClipboard(clipboard libsharing.Clipboard) {
	for _, item := range clipboard.Items {
		for _, flavor := range item.Flavors {
			if flavor.Type != typeUTF8PlainText || flavor.Promise {
				continue
			}
			b.cbMu.Lock()
			if !b.closed && b.callbacks.on_clipboard_text != nil {
				cText := C.CBytes(flavor.Data)
				C.applehp_call_clipboard_text(b.callbacks, (*C.char)(cText), C.int32_t(len(flavor.Data)))
				C.free(cText)
			}
			b.cbMu.Unlock()
			return
		}
	}
}

func (b *bridgeSession) OnClipboardProblem(kind int32, message string)      {}
func (b *bridgeSession) OnBell()                                            {}
func (b *bridgeSession) OnKeyboardSource(sourceID string, secureInput bool) {}
func (b *bridgeSession) OnStatus(status int32)                              {}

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

	b.cbMu.Lock()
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
	b.cbMu.Unlock()
}

func (b *bridgeSession) OnVideoAccessUnit(unit libsharing.VideoAccessUnit) {
	n := len(unit.Data)
	if n == 0 {
		return
	}

	b.unitMu.Lock()
	if b.unitFreed {
		b.unitMu.Unlock()
		return
	}
	if n > b.unitBufCap {
		newCap := n
		if b.unitBufCap*2 > newCap {
			newCap = b.unitBufCap * 2
		}
		newBuf := C.malloc(C.size_t(newCap))
		if newBuf == nil {
			b.unitMu.Unlock()
			return
		}
		if b.unitBuf != nil {
			C.free(b.unitBuf)
		}
		b.unitBuf = newBuf
		b.unitBufCap = newCap
	}
	dst := unsafe.Slice((*byte)(b.unitBuf), n)
	copy(dst, unit.Data)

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

	b.cbMu.Lock()
	if !b.closed && b.callbacks.on_video_unit != nil {
		C.applehp_call_video_unit(
			b.callbacks,
			(*C.uint8_t)(b.unitBuf),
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
	b.cbMu.Unlock()
	b.unitMu.Unlock()
}

func (b *bridgeSession) OnAudioFormat(format libsharing.AudioFormat)                        {}
func (b *bridgeSession) OnAudioPacket(packet libsharing.AudioPacket)                        {}
func (b *bridgeSession) OnMicrophoneOpened(format libsharing.AudioFormat)                   {}
func (b *bridgeSession) OnMicrophoneClosed()                                                {}
func (b *bridgeSession) OnFileTransferProgress(transferID int64, transferred, total int64)  {}
func (b *bridgeSession) OnFileTransferFinished(transferID int64, name string, ec int32, m string) {}
func (b *bridgeSession) OnDropDestination(dragID int64, path string)                        {}
func (b *bridgeSession) OnRemoteDrag(drag *libsharing.RemoteDrag)                           {}
func (b *bridgeSession) OnDeviceInfo(model, deviceColor, enclosureColor string)             {}

func (b *bridgeSession) OnMediaStopped(errorCode int32, message string) {
	b.cbMu.Lock()
	if !b.closed && b.callbacks.on_media_stopped != nil {
		cMsg := C.CString(message)
		C.applehp_call_media_stopped(b.callbacks, C.int32_t(errorCode), cMsg)
		C.free(unsafe.Pointer(cMsg))
	}
	b.cbMu.Unlock()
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
	opts.SharedClipboard = callbacks.on_clipboard_text != nil
	opts.Audio = false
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
	}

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
	hpOpts.PixelFormats = pixelFormats444SDR
	hpOpts.Audio = false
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
	if err := b.session.SendKeyCode(int32(keycode), int32(keyboardType), int32(keysym), down != 0); err != nil {
		return -1
	}
	return 0
}

//export applehp_send_clipboard_text
func applehp_send_clipboard_text(handle C.uint64_t, text *C.applehp_cchar_t, length C.int32_t) C.int32_t {
	b := lookupSession(uint64(handle))
	if b == nil || b.session == nil || text == nil || length < 0 {
		return -1
	}
	data := C.GoBytes(unsafe.Pointer(text), C.int(length))
	clipboard := libsharing.Clipboard{Items: []libsharing.ClipboardItem{{
		Flavors: []libsharing.ClipboardFlavor{{Type: typeUTF8PlainText, Data: data}},
	}}}
	if err := b.session.SetClipboard(clipboard); err != nil {
		return -1
	}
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
