//go:build windows

package main

import (
	"errors"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
	"unicode/utf16"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

var (
	modkernel32 = syscall.NewLazyDLL("kernel32.dll")
	moduser32   = syscall.NewLazyDLL("user32.dll")
	modgdi32    = syscall.NewLazyDLL("gdi32.dll")
	modadvapi32 = syscall.NewLazyDLL("advapi32.dll")
	modcomctl32 = syscall.NewLazyDLL("comctl32.dll")
	moddwmapi   = syscall.NewLazyDLL("dwmapi.dll")
	modshcore   = syscall.NewLazyDLL("shcore.dll")
	modshell32  = syscall.NewLazyDLL("shell32.dll")
	modole32    = syscall.NewLazyDLL("ole32.dll")

	procGetModuleHandleW         = modkernel32.NewProc("GetModuleHandleW")
	procGetCurrentProcess        = modkernel32.NewProc("GetCurrentProcess")
	procGetUserDefaultUILanguage = modkernel32.NewProc("GetUserDefaultUILanguage")
	procGlobalAlloc              = modkernel32.NewProc("GlobalAlloc")
	procGlobalFree               = modkernel32.NewProc("GlobalFree")
	procGlobalLock               = modkernel32.NewProc("GlobalLock")
	procGlobalUnlock             = modkernel32.NewProc("GlobalUnlock")
	procRtlMoveMemory            = modkernel32.NewProc("RtlMoveMemory")

	procRegisterClassExW          = moduser32.NewProc("RegisterClassExW")
	procCreateWindowExW           = moduser32.NewProc("CreateWindowExW")
	procDefWindowProcW            = moduser32.NewProc("DefWindowProcW")
	procDestroyWindow             = moduser32.NewProc("DestroyWindow")
	procShowWindow                = moduser32.NewProc("ShowWindow")
	procMoveWindow                = moduser32.NewProc("MoveWindow")
	procSetWindowPos              = moduser32.NewProc("SetWindowPos")
	procUpdateWindow              = moduser32.NewProc("UpdateWindow")
	procGetMessageW               = moduser32.NewProc("GetMessageW")
	procTranslateMessage          = moduser32.NewProc("TranslateMessage")
	procDispatchMessageW          = moduser32.NewProc("DispatchMessageW")
	procPostQuitMessage           = moduser32.NewProc("PostQuitMessage")
	procPostMessageW              = moduser32.NewProc("PostMessageW")
	procSendMessageW              = moduser32.NewProc("SendMessageW")
	procSetWindowTextW            = moduser32.NewProc("SetWindowTextW")
	procEnableWindow              = moduser32.NewProc("EnableWindow")
	procInvalidateRect            = moduser32.NewProc("InvalidateRect")
	procBeginPaint                = moduser32.NewProc("BeginPaint")
	procEndPaint                  = moduser32.NewProc("EndPaint")
	procGetClientRect             = moduser32.NewProc("GetClientRect")
	procGetWindowRect             = moduser32.NewProc("GetWindowRect")
	procAdjustWindowRectExForDpi  = moduser32.NewProc("AdjustWindowRectExForDpi")
	procAdjustWindowRectEx        = moduser32.NewProc("AdjustWindowRectEx")
	procSystemParametersInfoW     = moduser32.NewProc("SystemParametersInfoW")
	procLoadCursorW               = moduser32.NewProc("LoadCursorW")
	procLoadImageW                = moduser32.NewProc("LoadImageW")
	procDestroyIcon               = moduser32.NewProc("DestroyIcon")
	procGetDpiForWindow           = moduser32.NewProc("GetDpiForWindow")
	procGetDpiForSystem           = moduser32.NewProc("GetDpiForSystem")
	procSetProcessDpiAwarenessCtx = moduser32.NewProc("SetProcessDpiAwarenessContext")
	procSetProcessDPIAware        = moduser32.NewProc("SetProcessDPIAware")
	procGetDC                     = moduser32.NewProc("GetDC")
	procReleaseDC                 = moduser32.NewProc("ReleaseDC")
	procMonitorFromWindow         = moduser32.NewProc("MonitorFromWindow")
	procGetDeviceCaps             = modgdi32.NewProc("GetDeviceCaps")
	procSetProcessDpiAwareness    = modshcore.NewProc("SetProcessDpiAwareness")
	procGetDpiForMonitor          = modshcore.NewProc("GetDpiForMonitor")
	procTrackMouseEvent           = moduser32.NewProc("TrackMouseEvent")
	procMessageBoxW               = moduser32.NewProc("MessageBoxW")
	procSetTimer                  = moduser32.NewProc("SetTimer")
	procKillTimer                 = moduser32.NewProc("KillTimer")
	procCreatePopupMenu           = moduser32.NewProc("CreatePopupMenu")
	procAppendMenuW               = moduser32.NewProc("AppendMenuW")
	procTrackPopupMenuEx          = moduser32.NewProc("TrackPopupMenuEx")
	procDestroyMenu               = moduser32.NewProc("DestroyMenu")
	procGetKeyState               = moduser32.NewProc("GetKeyState")
	procOpenClipboard             = moduser32.NewProc("OpenClipboard")
	procEmptyClipboard            = moduser32.NewProc("EmptyClipboard")
	procSetClipboardData          = moduser32.NewProc("SetClipboardData")
	procCloseClipboard            = moduser32.NewProc("CloseClipboard")

	procOpenProcessToken    = modadvapi32.NewProc("OpenProcessToken")
	procGetTokenInformation = modadvapi32.NewProc("GetTokenInformation")
	procRegOpenKeyExW       = modadvapi32.NewProc("RegOpenKeyExW")
	procRegQueryValueExW    = modadvapi32.NewProc("RegQueryValueExW")
	procRegCloseKey         = modadvapi32.NewProc("RegCloseKey")

	procSetWindowSubclass    = modcomctl32.NewProc("SetWindowSubclass")
	procDefSubclassProc      = modcomctl32.NewProc("DefSubclassProc")
	procInitCommonControlsEx = modcomctl32.NewProc("InitCommonControlsEx")

	procDwmSetWindowAttribute = moddwmapi.NewProc("DwmSetWindowAttribute")

	procShellExecuteW        = modshell32.NewProc("ShellExecuteW")
	procSHBrowseForFolderW   = modshell32.NewProc("SHBrowseForFolderW")
	procSHGetPathFromIDListW = modshell32.NewProc("SHGetPathFromIDListW")
	procCoInitializeEx       = modole32.NewProc("CoInitializeEx")
	procCoUninitialize       = modole32.NewProc("CoUninitialize")
	procCoTaskMemFree        = modole32.NewProc("CoTaskMemFree")
)

const (
	wmCreate     = 0x0001
	wmDestroy    = 0x0002
	wmPaint      = 0x000F
	wmClose      = 0x0010
	wmEraseBkgnd = 0x0014
	wmDrawItem   = 0x002B
	wmSetIcon    = 0x0080
	wmKeyDown    = 0x0100
	wmCommand    = 0x0111
	wmTimer      = 0x0113
	wmMouseMove  = 0x0200
	wmMouseWheel = 0x020A
	wmMouseLeave = 0x02A3
	wmDpiChanged = 0x02E0
	wmAppLog     = 0x8001
	wmAppOpDone  = 0x8002

	swpNoMove     = 0x0002
	swpNoZOrder   = 0x0004
	swpNoActivate = 0x0010

	logPixelsX                = 88
	monitorDefaultToNearest   = 2
	mdtEffectiveDpi           = 0
	processPerMonitorDpiAware = 2

	windowClientW = int32(660)
	windowClientH = int32(652)
	windowStyle   = uint32(wsOverlapped | wsCaption | wsSysMenu | wsMinimizeBox | wsClipChildren)

	wsOverlapped   = 0x00000000
	wsCaption      = 0x00C00000
	wsSysMenu      = 0x00080000
	wsMinimizeBox  = 0x00020000
	wsVisible      = 0x10000000
	wsChild        = 0x40000000
	wsTabStop      = 0x00010000
	wsClipChildren = 0x02000000

	bsOwnerDraw = 0x0000000B

	odsSelected = 0x0001
	odsDisabled = 0x0004

	tmeLeave = 0x00000002

	swHide       = 0
	swShowNormal = 1
	swShow       = 5

	idcArrow       = 32512
	imageIcon      = 1
	lrDefaultColor = 0x0000

	spiGetWorkArea = 0x0030

	dwmwaUseImmersiveDarkMode = 20
	dwmwaWindowCornerPref     = 33
	dwmwcpRound               = 2

	mfString  = 0x00000000
	mfChecked = 0x00000008

	tpmLeftAlign = 0x0000
	tpmTopAlign  = 0x0000
	tpmReturnCmd = 0x0100
	tpmNoNotify  = 0x0080

	mbOK              = 0x00000000
	mbYesNo           = 0x00000004
	mbIconError       = 0x00000010
	mbIconWarning     = 0x00000030
	mbIconInformation = 0x00000040
	idYes             = 6

	hkeyCurrentUser  = syscall.Handle(0x80000001)
	hkeyLocalMachine = syscall.Handle(0x80000002)
	keyRead          = 0x20019
	regSZ            = 1
	regDword         = 4
	tokenQuery       = 0x0008
	tokenElevation   = 20

	bifReturnOnlyFSDirs = 0x00000001
	bifNewDialogStyle   = 0x00000040

	vkControl     = 0x11
	cfUnicodeText = 13
	gmemMoveable  = 0x0002

	timerIDAutoTrigger = 1
	timerIDAutoClose   = 2

	// DirectWrite font weights
	fwNormal   = 400
	fwSemiBold = 600
	fwBold     = 700

	// Alignment aliases matching d2d_bridge_windows.h
	hAlignLeft   = 0
	hAlignCenter = 1
	hAlignRight  = 2
	vAlignTop    = 0
	vAlignCenter = 1

	// Owner-drawn control IDs
	idBtnLang      = 1001
	idBtnRefresh   = 1002
	idSegLive      = 1010
	idSegOffline   = 1011
	idBtnTarget    = 1012
	idBtnBrowse    = 1013
	idBtnRescan    = 1014
	idPwrAuto      = 1020
	idPwrPerf      = 1021
	idPwrSafe      = 1022
	idChkSecondary = 1030
	idChkTestSign  = 1031
	idChkForceAll  = 1032
	idBtnInstall   = 1040
	idBtnUninstall = 1041
	idBtnDiagnose  = 1042
	idBtnClose     = 1043
	idBtnGitHub    = 1060
)

type point struct{ X, Y int32 }
type rect struct{ Left, Top, Right, Bottom int32 }

type wndClassExW struct {
	CbSize        uint32
	Style         uint32
	LpfnWndProc   uintptr
	CbClsExtra    int32
	CbWndExtra    int32
	HInstance     uintptr
	HIcon         uintptr
	HCursor       uintptr
	HbrBackground uintptr
	LpszMenuName  *uint16
	LpszClassName *uint16
	HIconSm       uintptr
}

type msgStruct struct {
	Hwnd    uintptr
	Message uint32
	_pad0   uint32
	WParam  uintptr
	LParam  uintptr
	Time    uint32
	Pt      point
	_pad1   uint32
}

type paintStruct struct {
	Hdc         uintptr
	FErase      int32
	RcPaint     rect
	FRestore    int32
	FIncUpdate  int32
	RgbReserved [32]byte
	_pad        uint32
}

type drawItemStruct struct {
	CtlType    uint32
	CtlID      uint32
	ItemID     uint32
	ItemAction uint32
	ItemState  uint32
	HwndItem   uintptr
	HDC        uintptr
	RcItem     rect
	ItemData   uintptr
}

type initCommonControlsEx struct {
	DwSize uint32
	DwICC  uint32
}

type trackMouseEventStruct struct {
	CbSize      uint32
	DwFlags     uint32
	HwndTrack   uintptr
	DwHoverTime uint32
}

type browseInfoW struct {
	hwndOwner      uintptr
	pidlRoot       uintptr
	pszDisplayName *uint16
	lpszTitle      *uint16
	ulFlags        uint32
	_pad0          uint32
	lpfn           uintptr
	lParam         uintptr
	iImage         int32
	_pad1          uint32
}

func rgb(r, g, b uint8) uint32 {
	return uint32(r) | (uint32(g) << 8) | (uint32(b) << 16)
}

func utf16Ptr(s string) *uint16 {
	p, err := syscall.UTF16PtrFromString(s)
	if err != nil {
		z := uint16(0)
		return &z
	}
	return p
}

type uiPalette struct {
	dark          bool
	bg            uint32
	cardBg        uint32
	cardBorder    uint32
	divider       uint32
	segTrack      uint32
	segTrackBdr   uint32
	segActiveBg   uint32
	segActiveBdr  uint32
	segHoverBg    uint32
	textPrimary   uint32
	textMuted     uint32
	accent        uint32
	accentHover   uint32
	accentPressed uint32
	orangeAccent  uint32
	dangerText    uint32
	dangerBorder  uint32
	dangerHoverBg uint32
	secBtnBg      uint32
	secBtnHover   uint32
	secBtnPressed uint32
	secBtnBorder  uint32
	disabledBg    uint32
	disabledText  uint32
	greenDot      uint32
	greenBg       uint32
	greenText     uint32
	blueDot       uint32
	blueBg        uint32
	blueText      uint32
	amberDot      uint32
	amberBg       uint32
	amberText     uint32
	redDot        uint32
	grayDot       uint32
	logBg         uint32
	logText       uint32
	scrollTrack   uint32
	scrollThumb   uint32
	chkBorder     uint32
	chkHoverBg    uint32
}

func getPalette(dark bool) uiPalette {
	if dark {
		return uiPalette{
			dark:          true,
			bg:            rgb(19, 23, 32),
			cardBg:        rgb(28, 35, 48),
			cardBorder:    rgb(47, 58, 79),
			divider:       rgb(43, 53, 72),
			segTrack:      rgb(20, 25, 35),
			segTrackBdr:   rgb(48, 59, 80),
			segActiveBg:   rgb(41, 52, 72),
			segActiveBdr:  rgb(74, 94, 128),
			segHoverBg:    rgb(32, 41, 56),
			textPrimary:   rgb(241, 245, 249),
			textMuted:     rgb(148, 163, 184),
			accent:        rgb(14, 132, 232),
			accentHover:   rgb(36, 152, 248),
			accentPressed: rgb(8, 102, 186),
			orangeAccent:  rgb(255, 79, 0),
			dangerText:    rgb(248, 113, 113),
			dangerBorder:  rgb(153, 56, 62),
			dangerHoverBg: rgb(64, 28, 34),
			secBtnBg:      rgb(37, 46, 63),
			secBtnHover:   rgb(49, 61, 84),
			secBtnPressed: rgb(30, 38, 52),
			secBtnBorder:  rgb(66, 80, 106),
			disabledBg:    rgb(34, 40, 53),
			disabledText:  rgb(100, 116, 139),
			greenDot:      rgb(34, 197, 94),
			greenBg:       rgb(20, 62, 42),
			greenText:     rgb(134, 239, 172),
			blueDot:       rgb(56, 189, 248),
			blueBg:        rgb(18, 52, 84),
			blueText:      rgb(186, 230, 253),
			amberDot:      rgb(251, 191, 36),
			amberBg:       rgb(66, 48, 18),
			amberText:     rgb(253, 224, 71),
			redDot:        rgb(248, 113, 113),
			grayDot:       rgb(100, 116, 139),
			logBg:         rgb(13, 17, 24),
			logText:       rgb(212, 228, 246),
			scrollTrack:   rgb(22, 28, 40),
			scrollThumb:   rgb(71, 85, 105),
			chkBorder:     rgb(96, 114, 144),
			chkHoverBg:    rgb(38, 48, 66),
		}
	}
	return uiPalette{
		dark:          false,
		bg:            rgb(243, 246, 250),
		cardBg:        rgb(255, 255, 255),
		cardBorder:    rgb(219, 227, 238),
		divider:       rgb(232, 238, 245),
		segTrack:      rgb(239, 243, 248),
		segTrackBdr:   rgb(218, 226, 237),
		segActiveBg:   rgb(255, 255, 255),
		segActiveBdr:  rgb(190, 206, 226),
		segHoverBg:    rgb(247, 250, 253),
		textPrimary:   rgb(15, 23, 42),
		textMuted:     rgb(92, 106, 126),
		accent:        rgb(0, 120, 212),
		accentHover:   rgb(16, 134, 224),
		accentPressed: rgb(0, 94, 166),
		orangeAccent:  rgb(255, 79, 0),
		dangerText:    rgb(198, 40, 40),
		dangerBorder:  rgb(235, 182, 182),
		dangerHoverBg: rgb(254, 242, 242),
		secBtnBg:      rgb(255, 255, 255),
		secBtnHover:   rgb(241, 246, 252),
		secBtnPressed: rgb(228, 237, 248),
		secBtnBorder:  rgb(203, 213, 225),
		disabledBg:    rgb(238, 242, 247),
		disabledText:  rgb(148, 163, 184),
		greenDot:      rgb(22, 163, 74),
		greenBg:       rgb(220, 252, 231),
		greenText:     rgb(21, 128, 61),
		blueDot:       rgb(2, 132, 199),
		blueBg:        rgb(224, 242, 254),
		blueText:      rgb(3, 105, 161),
		amberDot:      rgb(217, 119, 6),
		amberBg:       rgb(254, 243, 199),
		amberText:     rgb(180, 83, 9),
		redDot:        rgb(220, 38, 38),
		grayDot:       rgb(148, 163, 184),
		logBg:         rgb(248, 250, 252),
		logText:       rgb(30, 41, 59),
		scrollTrack:   rgb(236, 241, 247),
		scrollThumb:   rgb(186, 198, 214),
		chkBorder:     rgb(148, 163, 184),
		chkHoverBg:    rgb(241, 245, 249),
	}
}

type guiApp struct {
	hwnd             uintptr
	hInstance        uintptr
	dpi              int32
	lang             string
	pal              uiPalette
	str              uiStrings
	d2d              *d2dRenderer
	inWinPE          bool
	isAdmin          bool
	osDisplayName    string
	archDisplayName  string
	installerMachine uint16
	hasEmbedded      bool
	embeddedSysBytes int64
	cli              CLIOptions
	exitCode         int
	busy             bool

	// Live & Offline state
	liveStat        liveTelemetry
	isOfflineMode   bool
	powerMode       uint32
	optSecondaryHDD bool
	optTestSigning  bool
	optForceAll     bool

	detectedDrives []string
	offlineTarget  string
	targetInfo     OfflineTargetInfo

	// Hover tracking map[ctlID]bool
	hovered map[int32]bool

	// 100% owner-drawn child buttons (zero GDI controls, zero EDIT control)
	hBtnLang      uintptr
	hBtnRefresh   uintptr
	hSegLive      uintptr
	hSegOffline   uintptr
	hBtnTarget    uintptr
	hBtnBrowse    uintptr
	hBtnRescan    uintptr
	hPwrAuto      uintptr
	hPwrPerf      uintptr
	hPwrSafe      uintptr
	hChkSecondary uintptr
	hChkTestSign  uintptr
	hChkForceAll  uintptr
	hBtnInstall   uintptr
	hBtnUninstall uintptr
	hBtnDiagnose  uintptr
	hBtnClose     uintptr
	hBtnGitHub    uintptr

	hIconBig        uintptr
	hIconSmall      uintptr
	hClassIconBig   uintptr
	hClassIconSmall uintptr

	// Device-loss repaint retry guards (reset on successful EndDC)
	paintRetryCount int
	drawItemRetries map[int32]int

	// DirectWrite-rendered scrollable console log
	logMu       sync.Mutex
	logQueue    []string
	logLines    []string
	logScrollY  float32
	logMaxScrY  float32
	logAutoTail bool
	logFile     *os.File
}

var activeGUI *guiApp

func (a *guiApp) s(px int32) int32 {
	return int32(math.Round(float64(px) * float64(a.dpi) / 96.0))
}

func (a *guiApp) sf(px float32) float32 {
	return px * float32(a.dpi) / 96.0
}

func (a *guiApp) ptPx(pt float32) float32 {
	return pt * float32(a.dpi) / 72.0
}

func (a *guiApp) hairline() float32 {
	v := float32(a.dpi) / 96.0
	if v < 1.0 {
		return 1.0
	}
	return v
}

func (a *guiApp) uiFont() string {
	return UIFontForLang(a.lang)
}

func regReadString(root syscall.Handle, subkey, name string) (string, bool) {
	var h syscall.Handle
	r, _, _ := procRegOpenKeyExW.Call(uintptr(root), uintptr(unsafe.Pointer(utf16Ptr(subkey))), 0, keyRead, uintptr(unsafe.Pointer(&h)))
	if r != 0 {
		return "", false
	}
	defer procRegCloseKey.Call(uintptr(h))

	var vtype, size uint32
	r, _, _ = procRegQueryValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(utf16Ptr(name))), 0, uintptr(unsafe.Pointer(&vtype)), 0, uintptr(unsafe.Pointer(&size)))
	if r != 0 || size == 0 || (vtype != regSZ && vtype != 2) {
		return "", false
	}
	buf := make([]uint16, size/2+2)
	r, _, _ = procRegQueryValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(utf16Ptr(name))), 0, uintptr(unsafe.Pointer(&vtype)), uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&size)))
	if r != 0 {
		return "", false
	}
	return syscall.UTF16ToString(buf), true
}

func regReadDword(root syscall.Handle, subkey, name string) (uint32, bool) {
	var h syscall.Handle
	r, _, _ := procRegOpenKeyExW.Call(uintptr(root), uintptr(unsafe.Pointer(utf16Ptr(subkey))), 0, keyRead, uintptr(unsafe.Pointer(&h)))
	if r != 0 {
		return 0, false
	}
	defer procRegCloseKey.Call(uintptr(h))

	var vtype, val uint32
	sz := uint32(4)
	r, _, _ = procRegQueryValueExW.Call(uintptr(h), uintptr(unsafe.Pointer(utf16Ptr(name))), 0, uintptr(unsafe.Pointer(&vtype)), uintptr(unsafe.Pointer(&val)), uintptr(unsafe.Pointer(&sz)))
	if r != 0 || vtype != regDword {
		return 0, false
	}
	return val, true
}

func detectWinPE() bool {
	var h syscall.Handle
	r, _, _ := procRegOpenKeyExW.Call(uintptr(hkeyLocalMachine), uintptr(unsafe.Pointer(utf16Ptr(`SYSTEM\CurrentControlSet\Control\MiniNT`))), 0, keyRead, uintptr(unsafe.Pointer(&h)))
	if r == 0 {
		procRegCloseKey.Call(uintptr(h))
		return true
	}
	return strings.HasPrefix(strings.ToUpper(strings.TrimSpace(os.Getenv("SystemRoot"))), "X:")
}

func isSystemDarkTheme() bool {
	v, ok := regReadDword(hkeyCurrentUser, `Software\Microsoft\Windows\CurrentVersion\Themes\Personalize`, "AppsUseLightTheme")
	return ok && v == 0
}

func detectSystemLang() string {
	if procGetUserDefaultUILanguage.Find() == nil {
		id, _, _ := procGetUserDefaultUILanguage.Call()
		return DetectLangFromWinLangID(uint16(id))
	}
	return LangEN
}

func queryOSDisplayName(inWinPE bool, str uiStrings) string {
	if inWinPE {
		return str.osWinPE
	}
	const cv = `SOFTWARE\Microsoft\Windows NT\CurrentVersion`
	buildStr, _ := regReadString(hkeyLocalMachine, cv, "CurrentBuildNumber")
	dispVer, _ := regReadString(hkeyLocalMachine, cv, "DisplayVersion")
	ubr, hasUBR := regReadDword(hkeyLocalMachine, cv, "UBR")

	buildNum, _ := strconv.Atoi(strings.TrimSpace(buildStr))
	osName := "Windows"
	if buildNum >= 22000 {
		osName = "Windows 11"
	} else if prod, ok := regReadString(hkeyLocalMachine, cv, "ProductName"); ok && prod != "" {
		osName = prod
	}
	if dispVer != "" {
		osName += " " + dispVer
	} else if csd, ok := regReadString(hkeyLocalMachine, cv, "CSDVersion"); ok && csd != "" {
		osName += " " + csd
	}
	if buildNum > 0 {
		if hasUBR {
			osName += fmt.Sprintf(" (Build %d.%d)", buildNum, ubr)
		} else {
			osName += fmt.Sprintf(" (Build %d)", buildNum)
		}
	}
	return osName
}

func queryArchDisplayName(mach uint16) string {
	if mach == PEMachineARM64 {
		return "ARM64 (Windows on ARM)"
	}
	return "x64 (64-bit)"
}

func isProcessElevated(inWinPE bool) bool {
	if inWinPE {
		return true
	}
	proc, _, _ := procGetCurrentProcess.Call()
	var tok syscall.Handle
	if r, _, _ := procOpenProcessToken.Call(proc, tokenQuery, uintptr(unsafe.Pointer(&tok))); r == 0 {
		return false
	}
	defer syscall.CloseHandle(tok)
	var elev, retLen uint32
	r, _, _ := procGetTokenInformation.Call(uintptr(tok), tokenElevation, uintptr(unsafe.Pointer(&elev)), 4, uintptr(unsafe.Pointer(&retLen)))
	return r != 0 && elev != 0
}

func quoteWinArg(a string) string {
	if a == "" {
		return `""`
	}
	if !strings.ContainsAny(a, " \t\"") {
		return a
	}
	return `"` + strings.ReplaceAll(a, `"`, `\"`) + `"`
}

func tryRelaunchElevated(args []string) bool {
	if procShellExecuteW.Find() != nil {
		return false
	}
	exe, err := os.Executable()
	if err != nil {
		return false
	}
	var quoted []string
	for _, a := range args {
		quoted = append(quoted, quoteWinArg(a))
	}
	quoted = append(quoted, "--no-elevate")
	cwd, _ := os.Getwd()
	ret, _, _ := procShellExecuteW.Call(
		0,
		uintptr(unsafe.Pointer(utf16Ptr("runas"))),
		uintptr(unsafe.Pointer(utf16Ptr(exe))),
		uintptr(unsafe.Pointer(utf16Ptr(strings.Join(quoted, " ")))),
		uintptr(unsafe.Pointer(utf16Ptr(cwd))),
		swShowNormal,
	)
	return ret > 32
}

func openURL(u string) {
	if procShellExecuteW.Find() == nil {
		procShellExecuteW.Call(0, uintptr(unsafe.Pointer(utf16Ptr("open"))), uintptr(unsafe.Pointer(utf16Ptr(u))), 0, 0, swShowNormal)
	}
}

func copyTextToClipboard(hwnd uintptr, text string) {
	if text == "" {
		return
	}
	u16 := append(utf16.Encode([]rune(text)), 0)
	nbytes := uintptr(len(u16) * 2)
	hMem, _, _ := procGlobalAlloc.Call(gmemMoveable, nbytes)
	if hMem == 0 {
		return
	}
	owned := true
	defer func() {
		if owned {
			procGlobalFree.Call(hMem)
		}
	}()

	ptr, _, _ := procGlobalLock.Call(hMem)
	if ptr == 0 {
		return
	}
	procRtlMoveMemory.Call(ptr, uintptr(unsafe.Pointer(&u16[0])), nbytes)
	procGlobalUnlock.Call(hMem)

	if ok, _, _ := procOpenClipboard.Call(hwnd); ok == 0 {
		return
	}
	defer procCloseClipboard.Call()

	procEmptyClipboard.Call()
	if ret, _, _ := procSetClipboardData.Call(cfUnicodeText, hMem); ret != 0 {
		owned = false
	}
}

func (a *guiApp) queryLiveTelemetry() liveTelemetry {
	var st liveTelemetry
	if a.inWinPE {
		return st
	}
	if startVal, ok := regReadDword(hkeyLocalMachine, `SYSTEM\CurrentControlSet\Services\`+peinject.DriverService, "Start"); ok && startVal == 0 {
		st.driverRegFound = true
	}
	cli, err := ioctl.Open()
	if err != nil {
		st.queryFailed = !errors.Is(err, syscall.ERROR_FILE_NOT_FOUND) && !errors.Is(err, syscall.ERROR_PATH_NOT_FOUND)
		return st
	}
	defer cli.Close()
	gs, err := cli.GetGlobalStatus()
	if err != nil {
		st.queryFailed = true
		return st
	}
	st.driverRunning = true
	st.verMaj, st.verMin, st.verPat = gs.VersionMajor, gs.VersionMinor, gs.VersionPatch
	if gs.ABIVersion != ioctl.ABIVersion {
		st.incompatible = true
		return st
	}
	st.usedBytes = gs.TotalCacheUsedBytes
	st.budgetBytes = gs.TotalCacheBudgetBytes
	vols, err := cli.ListVolumes()
	if err != nil {
		st.queryFailed = true
		return st
	}
	st.setVolumes(vols)
	return st
}

func (a *guiApp) isWinPESystemDrive(cleanPath string) bool {
	if !a.inWinPE || !IsDriveRootPath(cleanPath) {
		return false
	}
	if strings.EqualFold(cleanPath, "X:") {
		return true
	}
	sysDrive := strings.ToUpper(filepath.VolumeName(os.Getenv("SystemRoot")))
	return sysDrive != "" && strings.EqualFold(cleanPath, sysDrive)
}

func (a *guiApp) pickBestOfflineDrive() string {
	if len(a.detectedDrives) == 0 {
		return ""
	}
	if a.inWinPE {
		for _, d := range a.detectedDrives {
			info := InspectOfflineTarget(d, a.installerMachine)
			if info.HasSystemHive && !info.ArchMismatch {
				return d
			}
		}
		return a.detectedDrives[0]
	}
	sysDrive := strings.ToUpper(filepath.VolumeName(os.Getenv("SystemRoot")))
	for _, d := range a.detectedDrives {
		if !strings.EqualFold(d, sysDrive) {
			return d
		}
	}
	return a.detectedDrives[0]
}

func (a *guiApp) rescanOfflineDrives(preserve string) {
	rawDrives := peinject.AutoDetectWindowsTargets()
	a.detectedDrives = a.detectedDrives[:0]
	for _, d := range rawDrives {
		clean := ExtractTargetPath(d)
		if a.isWinPESystemDrive(clean) {
			continue
		}
		a.detectedDrives = append(a.detectedDrives, clean)
	}

	cliPinned := ExtractTargetPath(a.cli.Target)
	cand := ExtractTargetPath(preserve)
	if cand == "" {
		cand = ExtractTargetPath(a.offlineTarget)
	}

	if cand != "" {
		if cliPinned != "" && strings.EqualFold(cand, cliPinned) {
			a.offlineTarget = cand
		} else {
			candInfo := InspectOfflineTarget(cand, a.installerMachine)
			if candInfo.HasSystemHive && !a.isWinPESystemDrive(cand) {
				a.offlineTarget = cand
			} else if best := a.pickBestOfflineDrive(); best != "" {
				a.offlineTarget = best
			} else if a.isWinPESystemDrive(cand) {
				a.offlineTarget = ""
			} else {
				a.offlineTarget = cand
			}
		}
	} else {
		a.offlineTarget = a.pickBestOfflineDrive()
	}

	a.targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
}

func (a *guiApp) calcOuterWindowSize(dpi int32) (int32, int32) {
	scale := func(px int32) int32 {
		return int32(math.Round(float64(px) * float64(dpi) / 96.0))
	}
	wr := rect{0, 0, scale(windowClientW), scale(windowClientH)}
	if procAdjustWindowRectExForDpi.Find() == nil {
		procAdjustWindowRectExForDpi.Call(uintptr(unsafe.Pointer(&wr)), uintptr(windowStyle), 0, 0, uintptr(dpi))
	} else {
		procAdjustWindowRectEx.Call(uintptr(unsafe.Pointer(&wr)), uintptr(windowStyle), 0, 0)
	}
	return wr.Right - wr.Left, wr.Bottom - wr.Top
}

func (a *guiApp) reloadWindowIcons(hwnd uintptr) {
	if a.hInstance == 0 || hwnd == 0 {
		return
	}
	if newBig, _, _ := procLoadImageW.Call(a.hInstance, 1, imageIcon, uintptr(a.s(32)), uintptr(a.s(32)), lrDefaultColor); newBig != 0 {
		oldBig := a.hIconBig
		a.hIconBig = newBig
		procSendMessageW.Call(hwnd, wmSetIcon, 1, newBig)
		if oldBig != 0 && oldBig != a.hClassIconBig && procDestroyIcon.Find() == nil {
			procDestroyIcon.Call(oldBig)
		}
	}
	if newSmall, _, _ := procLoadImageW.Call(a.hInstance, 1, imageIcon, uintptr(a.s(16)), uintptr(a.s(16)), lrDefaultColor); newSmall != 0 {
		oldSmall := a.hIconSmall
		a.hIconSmall = newSmall
		procSendMessageW.Call(hwnd, wmSetIcon, 0, newSmall)
		if oldSmall != 0 && oldSmall != a.hClassIconSmall && procDestroyIcon.Find() == nil {
			procDestroyIcon.Call(oldSmall)
		}
	}
}

func querySystemDPI() int32 {
	if procGetDpiForSystem.Find() == nil {
		if d, _, _ := procGetDpiForSystem.Call(); d >= 96 && d <= 480 {
			return int32(d)
		}
	}
	// Windows 7 SP1 / Windows 8.1 fallback via GDI GetDeviceCaps(LOGPIXELSX)
	if procGetDC.Find() == nil && procGetDeviceCaps.Find() == nil && procReleaseDC.Find() == nil {
		if hdc, _, _ := procGetDC.Call(0); hdc != 0 {
			d, _, _ := procGetDeviceCaps.Call(hdc, logPixelsX)
			procReleaseDC.Call(0, hdc)
			if d >= 96 && d <= 480 {
				return int32(d)
			}
		}
	}
	return 96
}

func queryWindowDPI(hwnd uintptr) int32 {
	if hwnd != 0 && procGetDpiForWindow.Find() == nil {
		if d, _, _ := procGetDpiForWindow.Call(hwnd); d >= 96 && d <= 480 {
			return int32(d)
		}
	}
	// Windows 8.1 per-monitor DPI fallback via shcore!GetDpiForMonitor
	if hwnd != 0 && procMonitorFromWindow.Find() == nil && procGetDpiForMonitor.Find() == nil {
		if hMon, _, _ := procMonitorFromWindow.Call(hwnd, monitorDefaultToNearest); hMon != 0 {
			var dpiX, dpiY uint32
			if hr, _, _ := procGetDpiForMonitor.Call(hMon, mdtEffectiveDpi, uintptr(unsafe.Pointer(&dpiX)), uintptr(unsafe.Pointer(&dpiY))); hr == 0 && dpiX >= 96 && dpiX <= 480 {
				return int32(dpiX)
			}
		}
	}
	return querySystemDPI()
}

func (a *guiApp) createControls(hwnd uintptr) {
	initialDPI := a.dpi
	if d := queryWindowDPI(hwnd); d >= 96 && d <= 480 {
		a.dpi = d
	}
	if a.dpi != initialDPI {
		winW, winH := a.calcOuterWindowSize(a.dpi)
		procSetWindowPos.Call(hwnd, 0, 0, 0, uintptr(winW), uintptr(winH), swpNoMove|swpNoZOrder|swpNoActivate)
		a.reloadWindowIcons(hwnd)
	}

	hasSubclass := procSetWindowSubclass.Find() == nil
	var subProc uintptr
	if hasSubclass {
		subProc = syscall.NewCallback(hoverSubclassProc)
	}

	makeOwnerBtn := func(id int32, x, y, w, h int32) uintptr {
		hw, _, _ := procCreateWindowExW.Call(
			0,
			uintptr(unsafe.Pointer(utf16Ptr("BUTTON"))),
			uintptr(unsafe.Pointer(utf16Ptr(""))),
			uintptr(wsChild|wsVisible|wsTabStop|bsOwnerDraw),
			uintptr(a.s(x)), uintptr(a.s(y)), uintptr(a.s(w)), uintptr(a.s(h)),
			hwnd, uintptr(id), a.hInstance, 0,
		)
		if hasSubclass {
			procSetWindowSubclass.Call(hw, subProc, uintptr(id), 0)
		}
		return hw
	}

	// Hero top-right 5-language switcher
	a.hBtnLang = makeOwnerBtn(idBtnLang, 540, 24, 100, 28)

	// Card 1 Refresh button
	a.hBtnRefresh = makeOwnerBtn(idBtnRefresh, 574, 108, 54, 24)

	// Card 2 Mode Segmented Tabs
	a.hSegLive = makeOwnerBtn(idSegLive, 35, 271, 294, 26)
	a.hSegOffline = makeOwnerBtn(idSegOffline, 331, 271, 294, 26)

	// Offline Target Row (shown only in Offline mode)
	a.hBtnTarget = makeOwnerBtn(idBtnTarget, 122, 310, 334, 28)
	a.hBtnBrowse = makeOwnerBtn(idBtnBrowse, 462, 310, 78, 28)
	a.hBtnRescan = makeOwnerBtn(idBtnRescan, 546, 310, 82, 28)

	// Power Profile 3-Pill Segmented Control
	a.hPwrAuto = makeOwnerBtn(idPwrAuto, 159, 313, 153, 24)
	a.hPwrPerf = makeOwnerBtn(idPwrPerf, 315, 313, 153, 24)
	a.hPwrSafe = makeOwnerBtn(idPwrSafe, 471, 313, 154, 24)

	// Fluent Checkboxes
	a.hChkSecondary = makeOwnerBtn(idChkSecondary, 32, 366, 596, 24)
	a.hChkTestSign = makeOwnerBtn(idChkTestSign, 32, 392, 596, 24)
	a.hChkForceAll = makeOwnerBtn(idChkForceAll, 32, 418, 596, 24)

	// Action Bar (aligned x=18..642)
	a.hBtnInstall = makeOwnerBtn(idBtnInstall, 18, 466, 194, 40)
	a.hBtnUninstall = makeOwnerBtn(idBtnUninstall, 220, 466, 134, 40)
	a.hBtnDiagnose = makeOwnerBtn(idBtnDiagnose, 362, 466, 136, 40)
	a.hBtnClose = makeOwnerBtn(idBtnClose, 506, 466, 136, 40)

	// Footer GitHub Link
	a.hBtnGitHub = makeOwnerBtn(idBtnGitHub, 444, 624, 198, 22)

	a.layoutModeControls()

	if a.inWinPE {
		a.pushLog(a.str.logReadyWinPE)
	} else {
		a.pushLog(a.str.logReadyLive)
		if !a.isOfflineMode {
			a.logRecoveryWarnings()
		}
	}
	if !a.isAdmin {
		a.pushLog(a.str.logNeedAdmin)
	}

	if a.cli.AutoInstall || a.cli.AutoUninstall {
		procSetTimer.Call(hwnd, timerIDAutoTrigger, 250, 0)
	}
}

func (a *guiApp) layoutModeControls() {
	if a.inWinPE {
		a.isOfflineMode = true
	}
	showOffline := uintptr(swHide)
	showLiveTestSign := uintptr(swShow)
	pwrY := int32(313)
	chkSecY := int32(366)
	chkForceY := int32(418)

	if a.isOfflineMode {
		showOffline = swShow
		showLiveTestSign = swHide
		pwrY = 351
		chkSecY = 390
		chkForceY = 418
	}

	procShowWindow.Call(a.hBtnTarget, showOffline)
	procShowWindow.Call(a.hBtnBrowse, showOffline)
	procShowWindow.Call(a.hBtnRescan, showOffline)
	procShowWindow.Call(a.hChkTestSign, showLiveTestSign)

	procMoveWindow.Call(a.hPwrAuto, uintptr(a.s(159)), uintptr(a.s(pwrY)), uintptr(a.s(153)), uintptr(a.s(24)), 1)
	procMoveWindow.Call(a.hPwrPerf, uintptr(a.s(315)), uintptr(a.s(pwrY)), uintptr(a.s(153)), uintptr(a.s(24)), 1)
	procMoveWindow.Call(a.hPwrSafe, uintptr(a.s(471)), uintptr(a.s(pwrY)), uintptr(a.s(154)), uintptr(a.s(24)), 1)

	procMoveWindow.Call(a.hChkSecondary, uintptr(a.s(32)), uintptr(a.s(chkSecY)), uintptr(a.s(596)), uintptr(a.s(24)), 1)
	procMoveWindow.Call(a.hChkForceAll, uintptr(a.s(32)), uintptr(a.s(chkForceY)), uintptr(a.s(596)), uintptr(a.s(24)), 1)

	enLive := uintptr(1)
	if a.inWinPE || a.busy {
		enLive = 0
	}
	procEnableWindow.Call(a.hSegLive, enLive)

	a.invalidateAll()
}

func (a *guiApp) repositionControls() {
	move := func(h uintptr, x, y, w, hgt int32) {
		if h != 0 {
			procMoveWindow.Call(h, uintptr(a.s(x)), uintptr(a.s(y)), uintptr(a.s(w)), uintptr(a.s(hgt)), 1)
		}
	}

	// Hero & Card 1
	move(a.hBtnLang, 540, 24, 100, 28)
	move(a.hBtnRefresh, 574, 108, 54, 24)

	// Card 2 Mode Segmented Tabs & Offline Target Row
	move(a.hSegLive, 35, 271, 294, 26)
	move(a.hSegOffline, 331, 271, 294, 26)
	move(a.hBtnTarget, 122, 310, 334, 28)
	move(a.hBtnBrowse, 462, 310, 78, 28)
	move(a.hBtnRescan, 546, 310, 82, 28)

	// Live-only checkbox
	move(a.hChkTestSign, 32, 392, 596, 24)

	// Action Bar
	move(a.hBtnInstall, 18, 466, 194, 40)
	move(a.hBtnUninstall, 220, 466, 134, 40)
	move(a.hBtnDiagnose, 362, 466, 136, 40)
	move(a.hBtnClose, 506, 466, 136, 40)

	// Footer GitHub Link
	move(a.hBtnGitHub, 444, 624, 198, 22)

	// Mode-dependent Power Profile pills + Secondary/Force checkboxes + invalidateAll
	a.layoutModeControls()
}

func (a *guiApp) onDpiChanged(hwnd, wParam, lParam uintptr) {
	newDPI := int32((wParam >> 16) & 0xFFFF)
	if newDPI == 0 {
		newDPI = int32(wParam & 0xFFFF)
	}
	if newDPI < 96 || newDPI > 480 {
		newDPI = queryWindowDPI(hwnd)
	}
	if newDPI < 96 || newDPI > 480 {
		return
	}

	oldDPI := a.dpi
	a.dpi = newDPI
	if oldDPI > 0 && !a.logAutoTail {
		a.logScrollY = a.logScrollY * float32(newDPI) / float32(oldDPI)
	}

	if lParam != 0 {
		suggested := *(**rect)(unsafe.Pointer(&lParam))
		if suggested != nil {
			winW := suggested.Right - suggested.Left
			winH := suggested.Bottom - suggested.Top
			if procAdjustWindowRectExForDpi.Find() == nil {
				winW, winH = a.calcOuterWindowSize(newDPI)
			}
			procSetWindowPos.Call(
				hwnd, 0,
				uintptr(suggested.Left), uintptr(suggested.Top),
				uintptr(winW), uintptr(winH),
				swpNoZOrder|swpNoActivate,
			)
		}
	} else {
		winW, winH := a.calcOuterWindowSize(newDPI)
		procSetWindowPos.Call(hwnd, 0, 0, 0, uintptr(winW), uintptr(winH), swpNoMove|swpNoZOrder|swpNoActivate)
	}

	a.repositionControls()
	a.reloadWindowIcons(hwnd)
	a.invalidateAll()
}

func (a *guiApp) invalidateAll() {
	if a.hwnd != 0 {
		procInvalidateRect.Call(a.hwnd, 0, 0)
	}
	for _, h := range []uintptr{
		a.hBtnLang, a.hBtnRefresh, a.hSegLive, a.hSegOffline,
		a.hBtnTarget, a.hBtnBrowse, a.hBtnRescan,
		a.hPwrAuto, a.hPwrPerf, a.hPwrSafe,
		a.hChkSecondary, a.hChkTestSign, a.hChkForceAll,
		a.hBtnInstall, a.hBtnUninstall, a.hBtnDiagnose, a.hBtnClose, a.hBtnGitHub,
	} {
		if h != 0 {
			procInvalidateRect.Call(h, 0, 0)
		}
	}
}

func hoverSubclassProc(hwnd, msg, wParam, lParam, uIdSubclass, dwRefData uintptr) uintptr {
	if activeGUI != nil {
		id := int32(uIdSubclass)
		switch msg {
		case wmMouseMove:
			if !activeGUI.hovered[id] {
				activeGUI.hovered[id] = true
				tme := trackMouseEventStruct{
					CbSize:    uint32(unsafe.Sizeof(trackMouseEventStruct{})),
					DwFlags:   tmeLeave,
					HwndTrack: hwnd,
				}
				procTrackMouseEvent.Call(uintptr(unsafe.Pointer(&tme)))
				procInvalidateRect.Call(hwnd, 0, 0)
			}
		case wmMouseLeave:
			if activeGUI.hovered[id] {
				activeGUI.hovered[id] = false
				procInvalidateRect.Call(hwnd, 0, 0)
			}
		}
	}
	ret, _, _ := procDefSubclassProc.Call(hwnd, msg, wParam, lParam)
	return ret
}

func mainWndProc(hwnd, msg, wParam, lParam uintptr) uintptr {
	a := activeGUI
	if a == nil {
		ret, _, _ := procDefWindowProcW.Call(hwnd, msg, wParam, lParam)
		return ret
	}

	switch msg {
	case wmCreate:
		a.hwnd = hwnd
		a.createControls(hwnd)
		return 0

	case wmEraseBkgnd:
		return 1 // Handled cleanly via Direct2D double-buffered WM_PAINT

	case wmPaint:
		a.onPaint(hwnd)
		return 0

	case wmDrawItem:
		dis := *(**drawItemStruct)(unsafe.Pointer(&lParam))
		a.onDrawItem(dis)
		return 1

	case wmDpiChanged:
		a.onDpiChanged(hwnd, wParam, lParam)
		return 0

	case wmMouseWheel:
		delta := int16((wParam >> 16) & 0xFFFF)
		if delta != 0 && a.logMaxScrY > 0 {
			step := float32(-delta) / 120.0 * a.sf(32)
			a.logAutoTail = false
			a.logScrollY += step
			if a.logScrollY < 0 {
				a.logScrollY = 0
			}
			if a.logScrollY >= a.logMaxScrY {
				a.logScrollY = a.logMaxScrY
				a.logAutoTail = true
			}
			a.invalidateConsole()
		}
		return 0

	case wmKeyDown:
		if wParam == 'C' {
			ks, _, _ := procGetKeyState.Call(vkControl)
			if (uint16(ks) & 0x8000) != 0 {
				copyTextToClipboard(hwnd, strings.Join(a.logLines, "\r\n"))
				return 0
			}
		}

	case wmCommand:
		id := int32(wParam & 0xFFFF)
		code := uint16((wParam >> 16) & 0xFFFF)
		if code == 0 {
			a.onCommand(id)
		}
		return 0

	case wmTimer:
		switch wParam {
		case timerIDAutoTrigger:
			procKillTimer.Call(hwnd, timerIDAutoTrigger)
			if a.cli.AutoInstall {
				a.startInstallOrInject()
			} else if a.cli.AutoUninstall {
				a.startUninstallOrRemove()
			}
			return 0
		case timerIDAutoClose:
			procKillTimer.Call(hwnd, timerIDAutoClose)
			procDestroyWindow.Call(hwnd)
			return 0
		}

	case wmAppLog:
		a.flushLogs()
		return 0

	case wmAppOpDone:
		a.flushLogs()
		a.setBusy(false)
		a.refreshAllStatus()
		if wParam != 0 {
			a.exitCode = 1
			a.showPopup(a.str.popupErrTitle, a.str.popupErrBody, mbOK|mbIconError)
		} else {
			doneMsg := a.str.popupDoneLive
			if lParam == 1 {
				doneMsg = a.str.popupDoneOffline
			} else if lParam == 2 {
				doneMsg = a.str.popupDoneUninstall
			} else if lParam == 3 {
				doneMsg = a.str.popupDoneRemove
			}
			a.showPopup(a.str.popupDoneTitle, doneMsg, mbOK|mbIconInformation)
		}
		if (a.cli.AutoInstall || a.cli.AutoUninstall) && a.cli.AutoCloseMs > 0 {
			procSetTimer.Call(hwnd, timerIDAutoClose, uintptr(a.cli.AutoCloseMs), 0)
		}
		return 0

	case wmClose:
		if a.busy {
			return 0
		}
		procDestroyWindow.Call(hwnd)
		return 0

	case wmDestroy:
		if a.hIconBig != 0 && a.hIconBig != a.hClassIconBig && procDestroyIcon.Find() == nil {
			procDestroyIcon.Call(a.hIconBig)
			a.hIconBig = 0
		}
		if a.hIconSmall != 0 && a.hIconSmall != a.hClassIconSmall && procDestroyIcon.Find() == nil {
			procDestroyIcon.Call(a.hIconSmall)
			a.hIconSmall = 0
		}
		procPostQuitMessage.Call(uintptr(a.exitCode))
		return 0
	}

	ret, _, _ := procDefWindowProcW.Call(hwnd, msg, wParam, lParam)
	return ret
}

func (a *guiApp) invalidateConsole() {
	if a.hwnd == 0 {
		return
	}
	r := rect{a.s(18), a.s(516), a.s(644), a.s(620)}
	procInvalidateRect.Call(a.hwnd, uintptr(unsafe.Pointer(&r)), 0)
}

func (a *guiApp) pushLog(line string) {
	ts := time.Now().Format("15:04:05")
	formatted := fmt.Sprintf("[%s] %s", ts, line)
	a.logMu.Lock()
	a.logQueue = append(a.logQueue, formatted)
	if a.logFile != nil {
		_, _ = fmt.Fprintln(a.logFile, formatted)
		_ = a.logFile.Sync()
	}
	a.logMu.Unlock()
	if a.hwnd != 0 {
		procPostMessageW.Call(a.hwnd, wmAppLog, 0, 0)
	}
}

func (a *guiApp) flushLogs() {
	a.logMu.Lock()
	if len(a.logQueue) == 0 {
		a.logMu.Unlock()
		return
	}
	batch := append([]string(nil), a.logQueue...)
	a.logQueue = a.logQueue[:0]
	a.logMu.Unlock()

	a.logLines = append(a.logLines, batch...)
	if len(a.logLines) > 300 {
		a.logLines = a.logLines[len(a.logLines)-300:]
	}
	a.logAutoTail = true
	a.invalidateConsole()
}

func (a *guiApp) setBusy(busy bool) {
	a.busy = busy
	en := uintptr(1)
	if busy {
		en = 0
	}
	for _, h := range []uintptr{
		a.hBtnInstall, a.hBtnUninstall, a.hBtnDiagnose, a.hBtnRefresh,
		a.hSegOffline, a.hBtnTarget, a.hBtnBrowse, a.hBtnRescan,
		a.hPwrAuto, a.hPwrPerf, a.hPwrSafe,
		a.hChkSecondary, a.hChkTestSign, a.hChkForceAll,
	} {
		procEnableWindow.Call(h, en)
	}
	if a.inWinPE || busy {
		procEnableWindow.Call(a.hSegLive, 0)
	} else {
		procEnableWindow.Call(a.hSegLive, 1)
	}
	a.invalidateAll()
}

func (a *guiApp) refreshAllStatus() {
	a.liveStat = a.queryLiveTelemetry()
	if a.isOfflineMode || a.inWinPE {
		a.rescanOfflineDrives(a.offlineTarget)
	} else {
		a.targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
	}
	a.osDisplayName = queryOSDisplayName(a.inWinPE, a.str)
	a.invalidateAll()
}

func (a *guiApp) switchLanguage(langCode string) {
	if langCode == a.lang {
		return
	}
	a.lang = langCode
	a.str = getStrings(langCode)
	a.osDisplayName = queryOSDisplayName(a.inWinPE, a.str)
	procSetWindowTextW.Call(a.hwnd, uintptr(unsafe.Pointer(utf16Ptr(a.str.winTitle))))
	a.invalidateAll()
}

func (a *guiApp) showLanguagePopup() {
	hMenu, _, _ := procCreatePopupMenu.Call()
	if hMenu == 0 {
		return
	}
	defer procDestroyMenu.Call(hMenu)

	for i, item := range SupportedLangs {
		flags := uintptr(mfString)
		if item.Code == a.lang {
			flags |= mfChecked
		}
		procAppendMenuW.Call(hMenu, flags, uintptr(i+1), uintptr(unsafe.Pointer(utf16Ptr(item.NativeLabel))))
	}

	var rc rect
	procGetWindowRect.Call(a.hBtnLang, uintptr(unsafe.Pointer(&rc)))
	cmd, _, _ := procTrackPopupMenuEx.Call(hMenu, tpmLeftAlign|tpmTopAlign|tpmReturnCmd|tpmNoNotify, uintptr(rc.Left), uintptr(rc.Bottom+2), a.hwnd, 0)
	if idx := int(cmd); idx >= 1 && idx <= len(SupportedLangs) {
		a.switchLanguage(SupportedLangs[idx-1].Code)
	}
}

func (a *guiApp) showTargetPopup() {
	a.rescanOfflineDrives(a.offlineTarget)
	hMenu, _, _ := procCreatePopupMenu.Call()
	if hMenu == 0 {
		return
	}
	defer procDestroyMenu.Call(hMenu)

	var candidates []string
	for _, drv := range a.detectedDrives {
		candidates = append(candidates, drv)
	}
	if a.offlineTarget != "" {
		found := false
		for _, c := range candidates {
			if strings.EqualFold(c, a.offlineTarget) {
				found = true
				break
			}
		}
		if !found {
			candidates = append([]string{a.offlineTarget}, candidates...)
		}
	}

	for i, cand := range candidates {
		info := InspectOfflineTarget(cand, a.installerMachine)
		lbl := cand
		if info.HasNtoskrnl {
			lbl = fmt.Sprintf("%s  ·  Windows %s", cand, FormatPEMachine(info.TargetMachine))
		} else if info.IsHiveOnlyStaging {
			lbl = fmt.Sprintf("%s  ·  %s", cand, a.str.stArchFolder)
		}
		flags := uintptr(mfString)
		if strings.EqualFold(cand, a.offlineTarget) {
			flags |= mfChecked
		}
		procAppendMenuW.Call(hMenu, flags, uintptr(i+1), uintptr(unsafe.Pointer(utf16Ptr(lbl))))
	}
	browseMenuID := len(candidates) + 1
	procAppendMenuW.Call(hMenu, mfString, uintptr(browseMenuID), uintptr(unsafe.Pointer(utf16Ptr(a.str.btnBrowse))))

	var rc rect
	procGetWindowRect.Call(a.hBtnTarget, uintptr(unsafe.Pointer(&rc)))
	cmd, _, _ := procTrackPopupMenuEx.Call(hMenu, tpmLeftAlign|tpmTopAlign|tpmReturnCmd|tpmNoNotify, uintptr(rc.Left), uintptr(rc.Bottom+2), a.hwnd, 0)
	choice := int(cmd)
	if choice == browseMenuID {
		a.browseOfflineFolder()
		return
	}
	if choice >= 1 && choice <= len(candidates) {
		a.offlineTarget = candidates[choice-1]
		a.targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
		a.invalidateAll()
	}
}

func (a *guiApp) browseOfflineFolder() {
	if procSHBrowseForFolderW.Find() != nil || procSHGetPathFromIDListW.Find() != nil {
		a.pushLog(a.str.logBrowseNoShell)
		return
	}
	if procCoInitializeEx.Find() == nil {
		hr, _, _ := procCoInitializeEx.Call(0, 2) // COINIT_APARTMENTTHREADED
		if (uint32(hr) == 0 || uint32(hr) == 1) && procCoUninitialize.Find() == nil {
			defer procCoUninitialize.Call()
		}
	}
	dispBuf := make([]uint16, 260)
	var bi browseInfoW
	bi.hwndOwner = a.hwnd
	bi.pszDisplayName = &dispBuf[0]
	bi.lpszTitle = utf16Ptr(a.str.browseTitle)
	bi.ulFlags = bifReturnOnlyFSDirs | bifNewDialogStyle

	pidl, _, _ := procSHBrowseForFolderW.Call(uintptr(unsafe.Pointer(&bi)))
	if pidl == 0 {
		return
	}
	if procCoTaskMemFree.Find() == nil {
		defer procCoTaskMemFree.Call(pidl)
	}
	pathBuf := make([]uint16, 520)
	if ok, _, _ := procSHGetPathFromIDListW.Call(pidl, uintptr(unsafe.Pointer(&pathBuf[0]))); ok != 0 {
		chosen := ExtractTargetPath(syscall.UTF16ToString(pathBuf))
		a.offlineTarget = chosen
		a.targetInfo = InspectOfflineTarget(chosen, a.installerMachine)
		a.pushLog(fmt.Sprintf(a.str.logBrowseChosen, chosen))
		a.invalidateAll()
	}
}

func (a *guiApp) onCommand(id int32) {
	switch id {
	case idBtnLang:
		a.showLanguagePopup()
	case idBtnRefresh:
		a.refreshAllStatus()
	case idSegLive:
		if !a.inWinPE && a.isOfflineMode {
			a.isOfflineMode = false
			a.layoutModeControls()
		}
	case idSegOffline:
		if !a.isOfflineMode {
			a.isOfflineMode = true
			a.rescanOfflineDrives(a.offlineTarget)
			a.layoutModeControls()
		}
	case idBtnTarget:
		a.showTargetPopup()
	case idBtnBrowse:
		a.browseOfflineFolder()
	case idBtnRescan:
		a.rescanOfflineDrives(a.offlineTarget)
		a.pushLog(fmt.Sprintf(a.str.logRescanDone, len(a.detectedDrives)))
		a.invalidateAll()
	case idPwrAuto:
		a.powerMode = PowerModeAuto
		a.invalidateAll()
	case idPwrPerf:
		a.powerMode = PowerModeAggressive
		a.invalidateAll()
	case idPwrSafe:
		a.powerMode = PowerModeSafeDesktop
		a.invalidateAll()
	case idChkSecondary:
		a.optSecondaryHDD = !a.optSecondaryHDD
		procInvalidateRect.Call(a.hChkSecondary, 0, 0)
	case idChkTestSign:
		a.optTestSigning = !a.optTestSigning
		procInvalidateRect.Call(a.hChkTestSign, 0, 0)
	case idChkForceAll:
		a.optForceAll = !a.optForceAll
		procInvalidateRect.Call(a.hChkForceAll, 0, 0)
	case idBtnInstall:
		a.startInstallOrInject()
	case idBtnUninstall:
		a.startUninstallOrRemove()
	case idBtnDiagnose:
		a.runDiagnostics()
	case idBtnClose:
		if !a.busy {
			procDestroyWindow.Call(a.hwnd)
		}
	case idBtnGitHub:
		openURL("https://github.com/AotianNeo/Anertia")
	}
}

func (a *guiApp) showPopup(title, body string, flags uint32) {
	if a.cli.AutoInstall || a.cli.AutoUninstall {
		return
	}
	procMessageBoxW.Call(a.hwnd, uintptr(unsafe.Pointer(utf16Ptr(body))), uintptr(unsafe.Pointer(utf16Ptr(title))), uintptr(flags))
}

func (a *guiApp) logInjectReport(rep peinject.InjectReport) {
	if rep.TargetRoot != "" || rep.ControlSet != "" {
		cs := rep.ControlSet
		if cs == "" {
			cs = "-"
		}
		a.pushLog(fmt.Sprintf("Target: %s | ControlSet: %s", rep.TargetRoot, cs))
	}
	if rep.TargetRoot != "" || len(rep.UpperFiltersNow) > 0 {
		filters := "(none)"
		if len(rep.UpperFiltersNow) > 0 {
			filters = strings.Join(rep.UpperFiltersNow, ", ")
		}
		a.pushLog("UpperFilters: " + filters)
	}
	if len(rep.BCDPathsPatched) > 0 {
		a.pushLog("BCD: " + strings.Join(rep.BCDPathsPatched, ", "))
	}
	for _, w := range rep.Warnings {
		a.pushLog("[!] " + w)
	}
}

func (a *guiApp) startInstallOrInject() {
	if a.busy {
		return
	}
	isOffline := a.isOfflineMode
	powerMode := a.powerMode
	cacheNonSys := a.optSecondaryHDD
	forceAll := a.optForceAll
	enableTestSign := a.optTestSigning
	str := a.str

	var targetInfo OfflineTargetInfo
	if isOffline {
		if a.cli.Target == "" {
			cur := ExtractTargetPath(a.offlineTarget)
			if cur == "" || a.isWinPESystemDrive(cur) || !InspectOfflineTarget(cur, a.installerMachine).HasSystemHive {
				a.rescanOfflineDrives("")
				a.invalidateAll()
			}
		}
		targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
		a.targetInfo = targetInfo
		var valErr error
		if a.isWinPESystemDrive(targetInfo.CleanRoot) {
			valErr = fmt.Errorf(str.errMissingHive, targetInfo.CleanRoot)
		} else {
			valErr = targetInfo.ValidateForInjectLocalized(str)
		}
		if valErr != nil {
			a.pushLog("[!] " + valErr.Error())
			a.showPopup(str.popupErrTitle, valErr.Error(), mbOK|mbIconError)
			if a.cli.AutoInstall {
				a.exitCode = 1
				if a.cli.AutoCloseMs > 0 {
					procSetTimer.Call(a.hwnd, timerIDAutoClose, uintptr(a.cli.AutoCloseMs), 0)
				}
			}
			return
		}
	}

	a.setBusy(true)
	go func() {
		var opErr error
		opKind := uintptr(0)
		if isOffline {
			opKind = 1
		}
		defer func() {
			errFlag := uintptr(0)
			if opErr != nil {
				errFlag = 1
			}
			procPostMessageW.Call(a.hwnd, wmAppOpDone, errFlag, opKind)
		}()

		a.pushLog(str.logUnpacking)
		pkgDir, _, cleanup, err := ResolveOrUnpackPayload(a.installerMachine)
		if err != nil {
			opErr = err
			a.pushLog(fmt.Sprintf(str.logUnpackErr, err))
			return
		}
		defer cleanup()

		opts := peinject.InjectOptions{
			PackageDir:          pkgDir,
			SkipBCD:             !enableTestSign,
			DeferWriteMs:        15000,
			PowerPolicyMode:     powerMode,
			ForceAllDisks:       forceAll,
			CacheNonSystemDisks: cacheNonSys,
		}

		if !isOffline {
			a.pushLog(str.logLiveInstalling)
			rep, ierr := peinject.InstallLive(opts)
			if ierr != nil {
				opErr = ierr
				a.logInjectReport(rep)
				a.pushLog(fmt.Sprintf(str.logLiveFail, ierr))
				return
			}
			a.logInjectReport(rep)
			a.pushLog("[+] " + str.logLiveDone)
		} else {
			opts.TargetRoot = targetInfo.CleanRoot
			if !targetInfo.IsDriveRoot || targetInfo.IsHiveOnlyStaging {
				opts.SkipDism = true
				opts.SkipBCD = true
				a.pushLog(str.logOfflineStaging)
			}
			a.pushLog(fmt.Sprintf(str.logOfflineInjecting, targetInfo.CleanRoot))
			rep, ierr := peinject.InjectOffline(opts)
			if ierr != nil {
				opErr = ierr
				a.logInjectReport(rep)
				a.pushLog(fmt.Sprintf(str.logOfflineFail, ierr))
				return
			}
			a.logInjectReport(rep)
			a.pushLog("[+] " + str.logOfflineDone)
		}
	}()
}

func (a *guiApp) startUninstallOrRemove() {
	if a.busy {
		return
	}
	isOffline := a.isOfflineMode
	if isOffline && a.cli.Target == "" {
		cur := ExtractTargetPath(a.offlineTarget)
		if cur == "" || a.isWinPESystemDrive(cur) || !InspectOfflineTarget(cur, a.installerMachine).HasSystemHive {
			a.rescanOfflineDrives("")
			a.invalidateAll()
		}
	}
	cleanTarget := ExtractTargetPath(a.offlineTarget)
	str := a.str

	if isOffline {
		info := InspectOfflineTarget(cleanTarget, a.installerMachine)
		a.targetInfo = info
		if cleanTarget == "" || !info.HasSystemHive || a.isWinPESystemDrive(cleanTarget) {
			msg := str.errMissingTarget
			if cleanTarget != "" {
				msg = fmt.Sprintf(str.errMissingHive, cleanTarget)
			}
			a.pushLog("[!] " + msg)
			a.showPopup(str.popupErrTitle, msg, mbOK|mbIconError)
			if a.cli.AutoUninstall {
				a.exitCode = 1
				if a.cli.AutoCloseMs > 0 {
					procSetTimer.Call(a.hwnd, timerIDAutoClose, uintptr(a.cli.AutoCloseMs), 0)
				}
			}
			return
		}
	}

	if !a.cli.AutoUninstall {
		prompt := str.confirmUninstall
		if isOffline {
			prompt = fmt.Sprintf(str.confirmRemoveFmt, cleanTarget)
		}
		ret, _, _ := procMessageBoxW.Call(a.hwnd, uintptr(unsafe.Pointer(utf16Ptr(prompt))), uintptr(unsafe.Pointer(utf16Ptr(str.confirmTitle))), mbYesNo|mbIconWarning)
		if ret != idYes {
			return
		}
	}

	a.setBusy(true)
	go func() {
		var opErr error
		opKind := uintptr(2)
		if isOffline {
			opKind = 3
		}
		defer func() {
			errFlag := uintptr(0)
			if opErr != nil {
				errFlag = 1
			}
			procPostMessageW.Call(a.hwnd, wmAppOpDone, errFlag, opKind)
		}()

		if !isOffline {
			a.pushLog(str.logUninstalling)
			// UninstallLive checks recovery status before issuing any flush.
			rep, uerr := peinject.UninstallLive(a.cli.DisableTestSigning)
			if uerr != nil {
				opErr = uerr
				a.logInjectReport(rep)
				a.pushLog(fmt.Sprintf(str.logUninstallFail, uerr))
				return
			}
			a.logInjectReport(rep)
			a.pushLog("[+] " + str.logUninstallDone)
		} else {
			a.pushLog(fmt.Sprintf(str.logRemovingOffline, cleanTarget))
			uopts := peinject.InjectOptions{
				TargetRoot:      cleanTarget,
				DisableTestSign: a.cli.DisableTestSigning && IsDriveRootPath(cleanTarget),
			}
			rep, uerr := peinject.UninjectOffline(uopts)
			if uerr != nil {
				opErr = uerr
				a.logInjectReport(rep)
				a.pushLog(fmt.Sprintf(str.logRemoveFail, uerr))
				return
			}
			a.logInjectReport(rep)
			a.pushLog("[+] " + fmt.Sprintf(str.logRemoveDone, cleanTarget))
		}
	}()
}

func (a *guiApp) logRecoveryWarnings() {
	for _, line := range a.liveStat.recoveryWarnings(a.str) {
		a.pushLog("[!] " + line)
	}
}

func (a *guiApp) runDiagnostics() {
	a.refreshAllStatus()
	if a.liveStat.queryFailed || a.liveStat.incompatible {
		label, _ := a.liveStat.bootStatus(a.str)
		a.pushLog("[!] " + label)
		return
	}
	if !a.liveStat.driverRunning {
		a.pushLog(a.str.logDiagNotRunning)
		return
	}
	a.pushLog(fmt.Sprintf(a.str.logDiagSummary,
		a.liveStat.verMaj, a.liveStat.verMin, a.liveStat.verPat,
		a.liveStat.activeVols,
		float64(a.liveStat.usedBytes)/(1024*1024),
		float64(a.liveStat.budgetBytes)/(1024*1024),
	))
	for _, v := range a.liveStat.volumes {
		a.pushLog(fmt.Sprintf(a.str.logDiagVolFmt, v.DiskNumber, v.PartitionNumber,
			float64(v.CacheUsedBytes)/(1024*1024), v.ReadHits, v.WriteAbsorbed, v.DeferWriteMs))
	}
	a.logRecoveryWarnings()
}

// ---------- Pure Direct2D + DirectWrite Window Rendering (Zero GDI Fallback) ----------

func (a *guiApp) onPaint(hwnd uintptr) {
	var ps paintStruct
	hdc, _, _ := procBeginPaint.Call(hwnd, uintptr(unsafe.Pointer(&ps)))
	recreateRepaint := false
	defer func() {
		procEndPaint.Call(hwnd, uintptr(unsafe.Pointer(&ps)))
		if recreateRepaint {
			procInvalidateRect.Call(hwnd, 0, 0)
		}
	}()

	var rc rect
	procGetClientRect.Call(hwnd, uintptr(unsafe.Pointer(&rc)))
	w, h := rc.Right-rc.Left, rc.Bottom-rc.Top
	if w <= 0 || h <= 0 {
		return
	}

	if !a.d2d.BeginDC(hdc, 0, 0, w, h) {
		return
	}

	fw, fh := float32(w), float32(h)
	// Window background
	a.d2d.FillRect(0, 0, fw, fh, a.pal.bg, 1.0)

	// 1. Hero Header Banner (y = 0..86)
	a.drawHeroBanner(fw)

	// 2. Environment & Accelerator Status Card (x = 18..642, y = 98..244)
	a.drawStatusCard()

	// 3. Deployment Mode & Options Card (x = 18..642, y = 256..454)
	a.drawDeploymentCard()

	// 4. DirectWrite Scrollable Console Log Card (x = 18..642, y = 518..618)
	a.drawConsoleCard()

	// 5. Footer Tagline (x = 20..442, y = 624..646)
	a.d2d.DrawText(
		a.str.footerHint, a.uiFont(), a.ptPx(8), fwNormal, a.pal.textMuted,
		a.sf(20), a.sf(624), a.sf(442), a.sf(646),
		hAlignLeft, vAlignCenter, false, true,
	)

	if !a.d2d.EndDC() {
		if a.paintRetryCount < 4 {
			a.paintRetryCount++
			recreateRepaint = true
		}
	} else {
		a.paintRetryCount = 0
	}
}

func (a *guiApp) drawHeroBanner(clientW float32) {
	heroH := a.sf(86)
	// True continuous Direct2D hardware linear gradient (#0B1120 -> #132F56)
	a.d2d.FillHGradient(0, 0, clientW, heroH, rgb(11, 17, 32), rgb(19, 47, 86))

	// Signature Anertia 2 DIP phase-transition hairline (International Orange -> Cobalt)
	splitX := a.sf(220)
	barH := a.sf(2)
	a.d2d.FillRect(0, heroH-barH, splitX, heroH, a.pal.orangeAccent, 1.0)
	a.d2d.FillRect(splitX, heroH-barH, clientW, heroH, rgb(32, 168, 245), 1.0)

	// 4x supersampled Direct2D Anertia Emblem bitmap (46x46 DIPs)
	a.d2d.DrawEmblem(a.sf(20), a.sf(20), a.sf(46), a.sf(46))

	// Brand Title (DirectWrite Segoe UI Bold, silky grayscale AA)
	a.d2d.DrawText(
		"Anertia", "Segoe UI", a.ptPx(16), fwBold, rgb(255, 255, 255),
		a.sf(78), a.sf(14), a.sf(182), a.sf(46),
		hAlignLeft, vAlignCenter, false, false,
	)

	// Version & Architecture Glass Pill
	badgeTxt := fmt.Sprintf("v%s  •  %s", appVersion, FormatPEMachine(a.installerMachine))
	a.d2d.DrawCard(a.sf(176), a.sf(21), a.sf(306), a.sf(42), a.sf(10), rgb(22, 54, 98), rgb(64, 156, 232), a.hairline())
	a.d2d.DrawText(
		badgeTxt, a.uiFont(), a.ptPx(8), fwSemiBold, rgb(196, 232, 255),
		a.sf(176), a.sf(21), a.sf(306), a.sf(42),
		hAlignCenter, vAlignCenter, false, true,
	)

	// Localized Hero Subtitle
	a.d2d.DrawText(
		a.str.heroSubtitle, a.uiFont(), a.ptPx(9), fwNormal, rgb(186, 212, 240),
		a.sf(78), a.sf(48), a.sf(530), a.sf(72),
		hAlignLeft, vAlignCenter, false, true,
	)
}

func (a *guiApp) drawStatusCard() {
	a.d2d.DrawCard(a.sf(18), a.sf(98), a.sf(642), a.sf(244), a.sf(10), a.pal.cardBg, a.pal.cardBorder, a.hairline())

	secTitle := a.str.secStatus
	if a.isOfflineMode {
		secTitle = a.str.secOfflineInfo
	}
	a.d2d.DrawText(
		secTitle, a.uiFont(), a.ptPx(10), fwSemiBold, a.pal.textPrimary,
		a.sf(32), a.sf(108), a.sf(368), a.sf(132),
		hAlignLeft, vAlignCenter, false, true,
	)

	// Privilege / Mode Pill Badge
	badgeBg, badgeTxtCol, badgeDot, badgeText := a.pal.amberBg, a.pal.amberText, a.pal.amberDot, a.str.badgeStdUser
	badgeLeft := a.sf(384)
	if a.inWinPE {
		badgeBg, badgeTxtCol, badgeDot, badgeText = a.pal.blueBg, a.pal.blueText, a.pal.blueDot, a.str.badgeWinPE
		badgeLeft = a.sf(438)
	} else if a.isAdmin {
		badgeBg, badgeTxtCol, badgeDot, badgeText = a.pal.greenBg, a.pal.greenText, a.pal.greenDot, a.str.badgeAdmin
		badgeLeft = a.sf(452)
	}
	a.d2d.FillRoundRect(badgeLeft, a.sf(109), a.sf(566), a.sf(131), a.sf(11), badgeBg, 1.0)
	a.d2d.FillEllipse(badgeLeft+a.sf(11), a.sf(120), a.sf(3.2), a.sf(3.2), badgeDot, 1.0)
	a.d2d.DrawText(
		badgeText, a.uiFont(), a.ptPx(8), fwSemiBold, badgeTxtCol,
		badgeLeft+a.sf(19), a.sf(109), a.sf(560), a.sf(131),
		hAlignLeft, vAlignCenter, false, true,
	)

	// OS + Architecture info row
	a.d2d.DrawText(a.str.lblOS+":", a.uiFont(), a.ptPx(8.5), fwNormal, a.pal.textMuted,
		a.sf(32), a.sf(138), a.sf(98), a.sf(158), hAlignLeft, vAlignCenter, false, true)
	a.d2d.DrawText(a.osDisplayName, a.uiFont(), a.ptPx(9), fwSemiBold, a.pal.textPrimary,
		a.sf(98), a.sf(138), a.sf(364), a.sf(158), hAlignLeft, vAlignCenter, false, true)

	a.d2d.DrawText(a.str.lblArch+":", a.uiFont(), a.ptPx(8.5), fwNormal, a.pal.textMuted,
		a.sf(372), a.sf(138), a.sf(448), a.sf(158), hAlignLeft, vAlignCenter, false, true)
	a.d2d.DrawText(a.archDisplayName, a.uiFont(), a.ptPx(9), fwSemiBold, a.pal.textPrimary,
		a.sf(448), a.sf(138), a.sf(628), a.sf(158), hAlignLeft, vAlignCenter, false, true)

	// Divider
	a.d2d.FillRect(a.sf(32), a.sf(165), a.sf(628), a.sf(165)+a.hairline(), a.pal.divider, 1.0)

	if !a.isOfflineMode {
		engDot, engVal := a.pal.grayDot, a.str.stNotInstalled
		if a.liveStat.incompatible {
			engDot, engVal = a.pal.amberDot, a.str.stVersionMismatch
		} else if a.liveStat.queryFailed {
			engDot, engVal = a.pal.amberDot, a.str.stUnavailable
		} else if a.liveStat.driverRunning {
			engDot = a.pal.greenDot
			engVal = fmt.Sprintf(a.str.stActiveFmt, a.liveStat.verMaj, a.liveStat.verMin, a.liveStat.verPat)
		} else if a.liveStat.driverRegFound {
			engDot = a.pal.amberDot
			engVal = a.str.stRegistered
		}

		cacheDot, cacheVal := a.pal.grayDot, a.str.stStandby
		if a.liveStat.queryFailed || a.liveStat.incompatible {
			cacheDot, cacheVal = a.pal.amberDot, a.str.stUnavailable
		} else if a.liveStat.driverRunning && a.liveStat.activeVols > 0 {
			cacheDot = a.pal.greenDot
			cacheVal = fmt.Sprintf(a.str.stDrivesFmt,
				a.liveStat.activeVols,
				float64(a.liveStat.usedBytes)/(1024*1024*1024),
				float64(a.liveStat.budgetBytes)/(1024*1024*1024),
			)
		}

		pwrDot, pwrVal := a.pal.grayDot, a.str.stStandby
		if a.liveStat.queryFailed || a.liveStat.incompatible {
			pwrDot, pwrVal = a.pal.amberDot, a.str.stUnavailable
		} else if a.liveStat.driverRunning && a.liveStat.activeVols > 0 {
			switch {
			case (a.liveStat.flagsUnion & ioctl.VolFlagPowerLowBatteryWT) != 0:
				pwrDot, pwrVal = a.pal.amberDot, a.str.stPwrLowBat
			case (a.liveStat.flagsUnion & ioctl.VolFlagPowerSafeDesktop) != 0:
				pwrDot, pwrVal = a.pal.blueDot, a.str.stPwrSafeDesk
			case (a.liveStat.flagsUnion & ioctl.VolFlagPowerBatteryOK) != 0:
				pwrDot, pwrVal = a.pal.greenDot, a.str.stPwrSmartBat
			default:
				pwrDot, pwrVal = a.pal.greenDot, a.str.stPwrAuto
			}
		}

		bootVal, level := a.liveStat.bootStatus(a.str)
		bootDot := a.pal.grayDot
		switch level {
		case healthy:
			bootDot = a.pal.greenDot
		case caution:
			bootDot = a.pal.amberDot
		case critical:
			bootDot = a.pal.redDot
		}

		a.drawStatusItem(32, 174, 286, a.str.itemEngine, engVal, engDot)
		a.drawStatusItem(342, 174, 286, a.str.itemCachePool, cacheVal, cacheDot)
		a.drawStatusItem(32, 208, 286, a.str.itemPowerSafety, pwrVal, pwrDot)
		a.drawStatusItem(342, 208, 286, a.str.itemBootAccel, bootVal, bootDot)
	} else {
		info := a.targetInfo
		tgtDot, tgtVal := a.pal.grayDot, a.str.stNoneSelected
		if info.CleanRoot != "" {
			tgtVal = info.CleanRoot
			if info.HasSystemHive {
				tgtDot = a.pal.greenDot
			} else {
				tgtDot = a.pal.amberDot
			}
		}

		archDot, archVal := a.pal.grayDot, a.str.stNoneSelected
		if info.ArchMismatch {
			archDot, archVal = a.pal.redDot, a.str.stArchMismatch
		} else if info.HasNtoskrnl {
			archDot, archVal = a.pal.greenDot, fmt.Sprintf(a.str.stArchMatched, FormatPEMachine(info.TargetMachine))
		} else if info.IsHiveOnlyStaging {
			archDot, archVal = a.pal.blueDot, a.str.stArchFolder
		}

		regDot, regVal := a.pal.grayDot, a.str.stRegMissing
		if info.HasSystemHive {
			regDot, regVal = a.pal.greenDot, a.str.stRegReady
		}

		modeDot, modeVal := a.pal.blueDot, a.str.stModeDrive
		if info.CleanRoot != "" && (!info.IsDriveRoot || info.IsHiveOnlyStaging) {
			modeVal = a.str.stModeFolder
		}

		a.drawStatusItem(32, 174, 286, a.str.itemTargetVol, tgtVal, tgtDot)
		a.drawStatusItem(342, 174, 286, a.str.itemArchGuard, archVal, archDot)
		a.drawStatusItem(32, 208, 286, a.str.itemSysRegistry, regVal, regDot)
		a.drawStatusItem(342, 208, 286, a.str.itemDeployType, modeVal, modeDot)
	}
}

func (a *guiApp) drawStatusItem(x, y, w float32, label, val string, dotColor uint32) {
	cy := a.sf(y + 12)
	a.d2d.FillEllipse(a.sf(x+5), cy, a.sf(3.8), a.sf(3.8), dotColor, 1.0)
	split := w * 0.46
	a.d2d.DrawText(label, a.uiFont(), a.ptPx(9), fwNormal, a.pal.textMuted,
		a.sf(x+16), a.sf(y), a.sf(x+split), a.sf(y+24), hAlignLeft, vAlignCenter, false, true)
	a.d2d.DrawText(val, a.uiFont(), a.ptPx(9), fwSemiBold, a.pal.textPrimary,
		a.sf(x+split+4), a.sf(y), a.sf(x+w), a.sf(y+24), hAlignRight, vAlignCenter, false, true)
}

func (a *guiApp) drawDeploymentCard() {
	a.d2d.DrawCard(a.sf(18), a.sf(256), a.sf(642), a.sf(454), a.sf(10), a.pal.cardBg, a.pal.cardBorder, a.hairline())

	// Mode Segmented Control Track
	a.d2d.DrawCard(a.sf(32), a.sf(268), a.sf(628), a.sf(300), a.sf(8), a.pal.segTrack, a.pal.segTrackBdr, a.hairline())

	pwrTrackTop := float32(310)
	if a.isOfflineMode {
		a.d2d.DrawText(a.str.lblTargetDrive, a.uiFont(), a.ptPx(9), fwSemiBold, a.pal.textPrimary,
			a.sf(32), a.sf(310), a.sf(118), a.sf(338), hAlignLeft, vAlignCenter, false, true)
		pwrTrackTop = 348
	}

	// Power Protection Segmented Track
	a.d2d.DrawText(a.str.lblPowerProfile, a.uiFont(), a.ptPx(9), fwSemiBold, a.pal.textPrimary,
		a.sf(32), a.sf(pwrTrackTop), a.sf(152), a.sf(pwrTrackTop+30), hAlignLeft, vAlignCenter, false, true)
	a.d2d.DrawCard(a.sf(156), a.sf(pwrTrackTop), a.sf(628), a.sf(pwrTrackTop+30), a.sf(7), a.pal.segTrack, a.pal.segTrackBdr, a.hairline())

	if !a.isOfflineMode {
		desc := a.str.pwrDescAuto
		if a.powerMode == PowerModeAggressive {
			desc = a.str.pwrDescPerf
		} else if a.powerMode == PowerModeSafeDesktop {
			desc = a.str.pwrDescSafe
		}
		a.d2d.DrawText(desc, a.uiFont(), a.ptPx(8), fwNormal, a.pal.textMuted,
			a.sf(158), a.sf(343), a.sf(628), a.sf(361), hAlignLeft, vAlignCenter, false, true)
	}
}

// drawConsoleCard renders the entire scrollable log console using DirectWrite + Direct2D
// so even monospace console glyphs are 100% silky-smooth antialiased at 200%+ Retina HiDPI.
func (a *guiApp) drawConsoleCard() {
	cardL, cardT, cardR, cardB := a.sf(18), a.sf(518), a.sf(642), a.sf(618)
	a.d2d.DrawCard(cardL, cardT, cardR, cardB, a.sf(8), a.pal.logBg, a.pal.cardBorder, a.hairline())

	padX := a.sf(10)
	padY := a.sf(7)
	sbReserve := a.sf(10)
	viewL := cardL + padX
	viewT := cardT + padY
	viewR := cardR - padX - sbReserve
	viewB := cardB - padY
	viewW := viewR - viewL
	viewH := viewB - viewT

	fontSz := a.ptPx(8.5)
	lineGap := a.sf(3)
	monoFam := "Consolas"

	heights := make([]float32, len(a.logLines))
	var totalH float32
	for i, line := range a.logLines {
		h := a.d2d.MeasureTextHeight(line, monoFam, fontSz, fwNormal, viewW)
		heights[i] = h
		totalH += h + lineGap
	}
	if totalH > lineGap {
		totalH -= lineGap
	}

	maxScroll := totalH - viewH
	if maxScroll < 0 {
		maxScroll = 0
	}
	a.logMaxScrY = maxScroll
	if a.logAutoTail {
		a.logScrollY = maxScroll
	}
	if a.logScrollY < 0 {
		a.logScrollY = 0
	}
	if a.logScrollY > maxScroll {
		a.logScrollY = maxScroll
	}

	a.d2d.PushClip(viewL, viewT, viewR, viewB)
	curY := viewT - a.logScrollY
	for i, line := range a.logLines {
		lh := heights[i]
		if curY+lh >= viewT-4 && curY <= viewB+4 {
			a.d2d.DrawText(
				line, monoFam, fontSz, fwNormal, a.pal.logText,
				viewL, curY, viewR, curY+lh+a.sf(2),
				hAlignLeft, vAlignTop, true, false,
			)
		}
		curY += lh + lineGap
	}
	a.d2d.PopClip()

	// Sleek Fluent rounded scrollbar thumb (Direct2D antialiased)
	if maxScroll > 0.5 && totalH > 0 {
		trackL := cardR - a.sf(9)
		trackR := cardR - a.sf(4.5)
		trackT := viewT
		trackB := viewB
		trackH := trackB - trackT
		a.d2d.FillRoundRect(trackL, trackT, trackR, trackB, a.sf(2.2), a.pal.scrollTrack, 1.0)

		thumbH := trackH * (viewH / totalH)
		if thumbH < a.sf(18) {
			thumbH = a.sf(18)
		}
		if thumbH > trackH {
			thumbH = trackH
		}
		ratio := a.logScrollY / maxScroll
		thumbT := trackT + (trackH-thumbH)*ratio
		a.d2d.FillRoundRect(trackL, thumbT, trackR, thumbT+thumbH, a.sf(2.2), a.pal.scrollThumb, 1.0)
	}
}

// ---------- Direct2D + DirectWrite Owner-Drawn Fluent Controls ----------

func (a *guiApp) onDrawItem(dis *drawItemStruct) {
	rc := dis.RcItem
	w, h := rc.Right-rc.Left, rc.Bottom-rc.Top
	if w <= 0 || h <= 0 {
		return
	}
	if !a.d2d.BeginDC(dis.HDC, rc.Left, rc.Top, w, h) {
		return
	}

	fw, fh := float32(w), float32(h)
	id := int32(dis.CtlID)
	pressed := (dis.ItemState & odsSelected) != 0
	disabled := (dis.ItemState & odsDisabled) != 0
	hover := a.hovered[id] && !disabled

	switch id {
	case idBtnLang:
		// Translucent glass button matched seamlessly to right edge of Hero gradient
		a.d2d.FillRect(0, 0, fw, fh, rgb(18, 43, 79), 1.0)
		bg := rgb(22, 58, 108)
		border := rgb(78, 162, 232)
		if pressed {
			bg = rgb(14, 42, 82)
		} else if hover {
			bg = rgb(30, 76, 138)
		}
		a.d2d.DrawCard(0, 0, fw, fh, a.sf(7), bg, border, a.hairline())
		a.d2d.DrawText(a.str.langButtonText, a.uiFont(), a.ptPx(8.5), fwSemiBold, rgb(235, 246, 255),
			0, 0, fw, fh, hAlignCenter, vAlignCenter, false, true)

	case idBtnRefresh:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.cardBg, 1.0)
		a.drawSecondaryButton(fw, fh, a.str.btnRefresh, a.ptPx(8), fwNormal, hover, pressed, disabled, a.sf(6))

	case idSegLive, idSegOffline:
		active := (id == idSegLive && !a.isOfflineMode) || (id == idSegOffline && a.isOfflineMode)
		lbl := a.str.modeLiveTab
		if id == idSegOffline {
			lbl = a.str.modeOfflineTab
		}
		a.drawSegmentPill(fw, fh, lbl, active, hover, disabled, a.sf(6), a.ptPx(9))

	case idPwrAuto, idPwrPerf, idPwrSafe:
		active := (id == idPwrAuto && a.powerMode == PowerModeAuto) ||
			(id == idPwrPerf && a.powerMode == PowerModeAggressive) ||
			(id == idPwrSafe && a.powerMode == PowerModeSafeDesktop)
		lbl := a.str.pwrAuto
		if id == idPwrPerf {
			lbl = a.str.pwrPerf
		} else if id == idPwrSafe {
			lbl = a.str.pwrSafe
		}
		a.drawSegmentPill(fw, fh, lbl, active, hover, disabled, a.sf(5), a.ptPx(8.5))

	case idBtnTarget:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.cardBg, 1.0)
		bg := a.pal.secBtnBg
		border := a.pal.secBtnBorder
		if hover {
			bg = a.pal.secBtnHover
			border = a.pal.accent
		} else if pressed {
			bg = a.pal.secBtnPressed
		}
		a.d2d.DrawCard(0, 0, fw, fh, a.sf(7), bg, border, a.hairline())
		txt := a.str.stNoneSelected
		if a.offlineTarget != "" {
			txt = a.offlineTarget
			if a.targetInfo.HasNtoskrnl {
				txt = fmt.Sprintf("%s  ·  Windows %s", a.offlineTarget, FormatPEMachine(a.targetInfo.TargetMachine))
			}
		}
		a.d2d.DrawText(txt, a.uiFont(), a.ptPx(9), fwSemiBold, a.pal.textPrimary,
			a.sf(10), 0, fw-a.sf(26), fh, hAlignLeft, vAlignCenter, false, true)
		a.d2d.DrawText("▾", a.uiFont(), a.ptPx(8.5), fwNormal, a.pal.textMuted,
			fw-a.sf(24), 0, fw-a.sf(6), fh, hAlignCenter, vAlignCenter, false, false)

	case idBtnBrowse, idBtnRescan:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.cardBg, 1.0)
		lbl := a.str.btnBrowse
		if id == idBtnRescan {
			lbl = a.str.btnRescan
		}
		a.drawSecondaryButton(fw, fh, lbl, a.ptPx(8.5), fwSemiBold, hover, pressed, disabled, a.sf(7))

	case idChkSecondary, idChkTestSign, idChkForceAll:
		checked, lbl := a.checkboxInfo(id)
		a.drawFluentCheckbox(fw, fh, checked, hover, disabled, lbl)

	case idBtnInstall:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.bg, 1.0)
		bg := a.pal.accent
		txtCol := rgb(255, 255, 255)
		if disabled {
			bg = a.pal.disabledBg
			txtCol = a.pal.disabledText
		} else if pressed {
			bg = a.pal.accentPressed
		} else if hover {
			bg = a.pal.accentHover
		}
		a.d2d.FillRoundRect(0, 0, fw, fh, a.sf(8), bg, 1.0)
		lbl := a.str.btnInstall
		if a.isOfflineMode {
			lbl = a.str.btnInjectOffline
		} else if a.liveStat.driverRunning || a.liveStat.driverRegFound {
			lbl = a.str.btnReinstall
		}
		a.d2d.DrawText(lbl, a.uiFont(), a.ptPx(9.5), fwSemiBold, txtCol,
			0, 0, fw, fh, hAlignCenter, vAlignCenter, false, true)

	case idBtnUninstall:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.bg, 1.0)
		bg := a.pal.secBtnBg
		border := a.pal.dangerBorder
		txtCol := a.pal.dangerText
		if disabled {
			bg = a.pal.disabledBg
			border = a.pal.secBtnBorder
			txtCol = a.pal.disabledText
		} else if pressed || hover {
			bg = a.pal.dangerHoverBg
		}
		a.d2d.DrawCard(0, 0, fw, fh, a.sf(8), bg, border, a.hairline())
		lbl := a.str.btnUninstall
		if a.isOfflineMode {
			lbl = a.str.btnRemoveOffline
		}
		a.d2d.DrawText(lbl, a.uiFont(), a.ptPx(9.5), fwSemiBold, txtCol,
			0, 0, fw, fh, hAlignCenter, vAlignCenter, false, true)

	case idBtnDiagnose, idBtnClose:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.bg, 1.0)
		lbl := a.str.btnDiagnose
		if id == idBtnClose {
			lbl = a.str.btnClose
		}
		a.drawSecondaryButton(fw, fh, lbl, a.ptPx(9.5), fwSemiBold, hover, pressed, disabled, a.sf(8))

	case idBtnGitHub:
		a.d2d.FillRect(0, 0, fw, fh, a.pal.bg, 1.0)
		col := a.pal.accent
		if hover {
			col = a.pal.accentHover
		}
		a.d2d.DrawText("GitHub: AotianNeo/Anertia ↗", a.uiFont(), a.ptPx(8), fwNormal, col,
			0, 0, fw, fh, hAlignRight, vAlignCenter, false, false)
	}

	if !a.d2d.EndDC() {
		if dis.HwndItem != 0 && a.drawItemRetries[id] < 4 {
			if a.drawItemRetries == nil {
				a.drawItemRetries = make(map[int32]int)
			}
			a.drawItemRetries[id]++
			procInvalidateRect.Call(dis.HwndItem, 0, 0)
		}
	} else if a.drawItemRetries != nil {
		delete(a.drawItemRetries, id)
	}
}

func (a *guiApp) drawSecondaryButton(w, h float32, text string, fontSize float32, weight int, hover, pressed, disabled bool, radius float32) {
	bg := a.pal.secBtnBg
	txtCol := a.pal.textPrimary
	if disabled {
		bg = a.pal.disabledBg
		txtCol = a.pal.disabledText
	} else if pressed {
		bg = a.pal.secBtnPressed
	} else if hover {
		bg = a.pal.secBtnHover
	}
	a.d2d.DrawCard(0, 0, w, h, radius, bg, a.pal.secBtnBorder, a.hairline())
	a.d2d.DrawText(text, a.uiFont(), fontSize, weight, txtCol, 0, 0, w, h, hAlignCenter, vAlignCenter, false, true)
}

func (a *guiApp) drawSegmentPill(w, h float32, text string, active, hover, disabled bool, radius, fontSize float32) {
	a.d2d.FillRect(0, 0, w, h, a.pal.segTrack, 1.0)
	if active {
		a.d2d.DrawCard(0, 0, w, h, radius, a.pal.segActiveBg, a.pal.segActiveBdr, a.hairline())
		a.d2d.DrawText(text, a.uiFont(), fontSize, fwSemiBold, a.pal.accent, 0, 0, w, h, hAlignCenter, vAlignCenter, false, true)
		return
	}
	if hover && !disabled {
		a.d2d.FillRoundRect(0, 0, w, h, radius, a.pal.segHoverBg, 1.0)
	}
	col := a.pal.textMuted
	if disabled {
		col = a.pal.disabledText
	}
	a.d2d.DrawText(text, a.uiFont(), fontSize, fwNormal, col, 0, 0, w, h, hAlignCenter, vAlignCenter, false, true)
}

func (a *guiApp) checkboxInfo(id int32) (bool, string) {
	switch id {
	case idChkSecondary:
		return a.optSecondaryHDD, a.str.chkSecondaryHDD
	case idChkTestSign:
		return a.optTestSigning, a.str.chkTestSigning
	case idChkForceAll:
		return a.optForceAll, a.str.chkForceAllDisks
	}
	return false, ""
}

func (a *guiApp) drawFluentCheckbox(w, h float32, checked, hover, disabled bool, text string) {
	a.d2d.FillRect(0, 0, w, h, a.pal.cardBg, 1.0)
	if hover {
		a.d2d.FillRoundRect(0, 0, w, h, a.sf(5), a.pal.chkHoverBg, 1.0)
	}

	boxSz := a.sf(15)
	bx := a.sf(4)
	by := (h - boxSz) * 0.5

	boxFill := a.pal.cardBg
	boxBorder := a.pal.chkBorder
	if checked {
		boxFill = a.pal.accent
		boxBorder = a.pal.accent
		if disabled {
			boxFill = a.pal.disabledText
			boxBorder = a.pal.disabledText
		}
	} else if hover {
		boxBorder = a.pal.accent
	}
	a.d2d.DrawCard(bx, by, bx+boxSz, by+boxSz, a.sf(4), boxFill, boxBorder, a.hairline())

	if checked {
		sw := a.sf(1.85)
		p1x, p1y := bx+boxSz*0.23, by+boxSz*0.52
		p2x, p2y := bx+boxSz*0.43, by+boxSz*0.73
		p3x, p3y := bx+boxSz*0.79, by+boxSz*0.30
		a.d2d.DrawLine(p1x, p1y, p2x, p2y, rgb(255, 255, 255), 1.0, sw, true)
		a.d2d.DrawLine(p2x, p2y, p3x, p3y, rgb(255, 255, 255), 1.0, sw, true)
	}

	txtCol := a.pal.textPrimary
	if disabled {
		txtCol = a.pal.disabledText
	}
	a.d2d.DrawText(text, a.uiFont(), a.ptPx(9), fwNormal, txtCol,
		bx+boxSz+a.sf(9), 0, w-a.sf(4), h, hAlignLeft, vAlignCenter, false, true)
}

func main() {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()

	cliOpts, _ := ParseCLIOptions(os.Args[1:])
	inPE := detectWinPE()
	admin := isProcessElevated(inPE)

	if !admin && !cliOpts.NoElevate {
		if tryRelaunchElevated(os.Args[1:]) {
			os.Exit(0)
		}
	}

	if procSetProcessDpiAwarenessCtx.Find() == nil {
		procSetProcessDpiAwarenessCtx.Call(^uintptr(3)) // Win10 1703+ PerMonitorV2 (-4)
	} else if procSetProcessDpiAwareness.Find() == nil {
		procSetProcessDpiAwareness.Call(processPerMonitorDpiAware) // Win8.1 Per-Monitor DPI
	} else if procSetProcessDPIAware.Find() == nil {
		procSetProcessDPIAware.Call() // Win7 SP1 System DPI Aware
	}

	if procInitCommonControlsEx.Find() == nil {
		icc := initCommonControlsEx{
			DwSize: uint32(unsafe.Sizeof(initCommonControlsEx{})),
			DwICC:  0x000040FF,
		}
		procInitCommonControlsEx.Call(uintptr(unsafe.Pointer(&icc)))
	}

	// Mandatory Direct2D + DirectWrite renderer initialization (zero GDI fallback!)
	d2d, d2dErr := newD2DRenderer()
	if d2dErr != nil {
		msg := fmt.Sprintf("Failed to initialize Direct2D / DirectWrite renderer:\n%v", d2dErr)
		procMessageBoxW.Call(0, uintptr(unsafe.Pointer(utf16Ptr(msg))), uintptr(unsafe.Pointer(utf16Ptr("Anertia Setup Error"))), mbOK|mbIconError)
		os.Exit(1)
	}
	defer d2d.Close()

	hInst, _, _ := procGetModuleHandleW.Call(0)
	dpi := querySystemDPI()

	lang := detectSystemLang()
	if cliOpts.Lang != "" {
		lang = cliOpts.Lang
	}
	dark := isSystemDarkTheme()
	if cliOpts.Theme == "light" {
		dark = false
	} else if cliOpts.Theme == "dark" {
		dark = true
	}

	str := getStrings(lang)
	mach := InstallerArchMachine()
	hasEmb, embSz := HasEmbeddedPayload()

	app := &guiApp{
		hInstance:        hInst,
		dpi:              dpi,
		lang:             lang,
		pal:              getPalette(dark),
		str:              str,
		d2d:              d2d,
		inWinPE:          inPE,
		isAdmin:          admin,
		osDisplayName:    queryOSDisplayName(inPE, str),
		archDisplayName:  queryArchDisplayName(mach),
		installerMachine: mach,
		hasEmbedded:      hasEmb,
		embeddedSysBytes: embSz,
		cli:              cliOpts,
		powerMode:        cliOpts.PowerMode,
		optSecondaryHDD:  cliOpts.CacheNonSystem,
		optTestSigning:   !cliOpts.SkipBCD,
		optForceAll:      cliOpts.ForceAllDisks,
		hovered:          make(map[int32]bool),
		drawItemRetries:  make(map[int32]int),
		logAutoTail:      true,
	}
	if inPE || cliOpts.Mode == "offline" {
		app.isOfflineMode = true
	}
	if cliOpts.LogFile != "" {
		_ = os.MkdirAll(filepath.Dir(cliOpts.LogFile), 0o755)
		if lf, err := os.OpenFile(cliOpts.LogFile, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644); err == nil {
			app.logFile = lf
			defer lf.Close()
		}
	}

	app.liveStat = app.queryLiveTelemetry()
	app.rescanOfflineDrives(cliOpts.Target)
	activeGUI = app

	// Window taskbar/titlebar icons from embedded .rsrc (RT_GROUP_ICON ID 1)
	app.hIconBig, _, _ = procLoadImageW.Call(hInst, 1, imageIcon, uintptr(app.s(32)), uintptr(app.s(32)), lrDefaultColor)
	app.hIconSmall, _, _ = procLoadImageW.Call(hInst, 1, imageIcon, uintptr(app.s(16)), uintptr(app.s(16)), lrDefaultColor)
	app.hClassIconBig = app.hIconBig
	app.hClassIconSmall = app.hIconSmall

	hCursor, _, _ := procLoadCursorW.Call(0, idcArrow)
	clsName := utf16Ptr("AnertiaDirect2DSetupWindow")

	wc := wndClassExW{
		CbSize:        uint32(unsafe.Sizeof(wndClassExW{})),
		Style:         0x0003,
		LpfnWndProc:   syscall.NewCallback(mainWndProc),
		HInstance:     hInst,
		HIcon:         app.hClassIconBig,
		HCursor:       hCursor,
		HbrBackground: 0,
		LpszClassName: clsName,
		HIconSm:       app.hClassIconSmall,
	}
	procRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc)))

	winW, winH := app.calcOuterWindowSize(app.dpi)

	var workArea rect
	posX, posY := int32(80), int32(60)
	if ok, _, _ := procSystemParametersInfoW.Call(spiGetWorkArea, 0, uintptr(unsafe.Pointer(&workArea)), 0); ok != 0 {
		posX = workArea.Left + (workArea.Right-workArea.Left-winW)/2
		posY = workArea.Top + (workArea.Bottom-workArea.Top-winH)/2
		if posX < workArea.Left {
			posX = workArea.Left
		}
		if posY < workArea.Top {
			posY = workArea.Top
		}
	}

	hwnd, _, _ := procCreateWindowExW.Call(
		0,
		uintptr(unsafe.Pointer(clsName)),
		uintptr(unsafe.Pointer(utf16Ptr(app.str.winTitle))),
		uintptr(windowStyle),
		uintptr(posX), uintptr(posY), uintptr(winW), uintptr(winH),
		0, 0, hInst, 0,
	)
	if hwnd == 0 {
		os.Exit(1)
	}
	app.hwnd = hwnd

	if procDwmSetWindowAttribute.Find() == nil {
		if app.pal.dark {
			val := int32(1)
			procDwmSetWindowAttribute.Call(hwnd, dwmwaUseImmersiveDarkMode, uintptr(unsafe.Pointer(&val)), 4)
		}
		corner := int32(dwmwcpRound)
		procDwmSetWindowAttribute.Call(hwnd, dwmwaWindowCornerPref, uintptr(unsafe.Pointer(&corner)), 4)
	}

	if app.hIconBig != 0 {
		procSendMessageW.Call(hwnd, wmSetIcon, 1, app.hIconBig)
	}
	if app.hIconSmall != 0 {
		procSendMessageW.Call(hwnd, wmSetIcon, 0, app.hIconSmall)
	}

	procShowWindow.Call(hwnd, swShow)
	procUpdateWindow.Call(hwnd)

	var m msgStruct
	for {
		ret, _, _ := procGetMessageW.Call(uintptr(unsafe.Pointer(&m)), 0, 0, 0)
		if int32(ret) <= 0 {
			break
		}
		procTranslateMessage.Call(uintptr(unsafe.Pointer(&m)))
		procDispatchMessageW.Call(uintptr(unsafe.Pointer(&m)))
	}

	os.Exit(app.exitCode)
}
