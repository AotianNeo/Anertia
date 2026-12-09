//go:build windows

package main

import (
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

const appVersion = "1.1.0"

var (
	modkernel32 = syscall.NewLazyDLL("kernel32.dll")
	moduser32   = syscall.NewLazyDLL("user32.dll")
	modgdi32    = syscall.NewLazyDLL("gdi32.dll")
	modadvapi32 = syscall.NewLazyDLL("advapi32.dll")
	modcomctl32 = syscall.NewLazyDLL("comctl32.dll")
	moddwmapi   = syscall.NewLazyDLL("dwmapi.dll")
	moduxtheme  = syscall.NewLazyDLL("uxtheme.dll")
	modshell32  = syscall.NewLazyDLL("shell32.dll")
	modole32    = syscall.NewLazyDLL("ole32.dll")

	procGetModuleHandleW         = modkernel32.NewProc("GetModuleHandleW")
	procGetCurrentProcess        = modkernel32.NewProc("GetCurrentProcess")
	procGetUserDefaultUILanguage = modkernel32.NewProc("GetUserDefaultUILanguage")

	procRegisterClassExW          = moduser32.NewProc("RegisterClassExW")
	procCreateWindowExW           = moduser32.NewProc("CreateWindowExW")
	procDefWindowProcW            = moduser32.NewProc("DefWindowProcW")
	procDestroyWindow             = moduser32.NewProc("DestroyWindow")
	procShowWindow                = moduser32.NewProc("ShowWindow")
	procMoveWindow                = moduser32.NewProc("MoveWindow")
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
	procDrawIconEx                = moduser32.NewProc("DrawIconEx")
	procFillRect                  = moduser32.NewProc("FillRect")
	procDrawTextW                 = moduser32.NewProc("DrawTextW")
	procGetDpiForWindow           = moduser32.NewProc("GetDpiForWindow")
	procGetDpiForSystem           = moduser32.NewProc("GetDpiForSystem")
	procSetProcessDpiAwarenessCtx = moduser32.NewProc("SetProcessDpiAwarenessContext")
	procSetProcessDPIAware        = moduser32.NewProc("SetProcessDPIAware")
	procTrackMouseEvent           = moduser32.NewProc("TrackMouseEvent")
	procMessageBoxW               = moduser32.NewProc("MessageBoxW")
	procSetTimer                  = moduser32.NewProc("SetTimer")
	procKillTimer                 = moduser32.NewProc("KillTimer")
	procCreatePopupMenu           = moduser32.NewProc("CreatePopupMenu")
	procAppendMenuW               = moduser32.NewProc("AppendMenuW")
	procTrackPopupMenuEx          = moduser32.NewProc("TrackPopupMenuEx")
	procDestroyMenu               = moduser32.NewProc("DestroyMenu")

	procCreateFontIndirectW    = modgdi32.NewProc("CreateFontIndirectW")
	procCreateSolidBrush       = modgdi32.NewProc("CreateSolidBrush")
	procCreatePen              = modgdi32.NewProc("CreatePen")
	procSelectObject           = modgdi32.NewProc("SelectObject")
	procDeleteObject           = modgdi32.NewProc("DeleteObject")
	procSetBkMode              = modgdi32.NewProc("SetBkMode")
	procSetBkColor             = modgdi32.NewProc("SetBkColor")
	procSetTextColor           = modgdi32.NewProc("SetTextColor")
	procRoundRect              = modgdi32.NewProc("RoundRect")
	procEllipse                = modgdi32.NewProc("Ellipse")
	procMoveToEx               = modgdi32.NewProc("MoveToEx")
	procLineTo                 = modgdi32.NewProc("LineTo")
	procPolygon                = modgdi32.NewProc("Polygon")
	procCreateCompatibleDC     = modgdi32.NewProc("CreateCompatibleDC")
	procCreateCompatibleBitmap = modgdi32.NewProc("CreateCompatibleBitmap")
	procBitBlt                 = modgdi32.NewProc("BitBlt")
	procDeleteDC               = modgdi32.NewProc("DeleteDC")
	procGetStockObject         = modgdi32.NewProc("GetStockObject")

	procOpenProcessToken    = modadvapi32.NewProc("OpenProcessToken")
	procGetTokenInformation = modadvapi32.NewProc("GetTokenInformation")
	procRegOpenKeyExW       = modadvapi32.NewProc("RegOpenKeyExW")
	procRegQueryValueExW    = modadvapi32.NewProc("RegQueryValueExW")
	procRegCloseKey         = modadvapi32.NewProc("RegCloseKey")

	procSetWindowSubclass    = modcomctl32.NewProc("SetWindowSubclass")
	procDefSubclassProc      = modcomctl32.NewProc("DefSubclassProc")
	procInitCommonControlsEx = modcomctl32.NewProc("InitCommonControlsEx")

	procDwmSetWindowAttribute = moddwmapi.NewProc("DwmSetWindowAttribute")
	procSetWindowTheme        = moduxtheme.NewProc("SetWindowTheme")

	procShellExecuteW        = modshell32.NewProc("ShellExecuteW")
	procSHBrowseForFolderW   = modshell32.NewProc("SHBrowseForFolderW")
	procSHGetPathFromIDListW = modshell32.NewProc("SHGetPathFromIDListW")
	procCoInitializeEx       = modole32.NewProc("CoInitializeEx")
	procCoTaskMemFree        = modole32.NewProc("CoTaskMemFree")
)

const (
	wmCreate         = 0x0001
	wmDestroy        = 0x0002
	wmPaint          = 0x000F
	wmClose          = 0x0010
	wmEraseBkgnd     = 0x0014
	wmDrawItem       = 0x002B
	wmSetFont        = 0x0030
	wmSetIcon        = 0x0080
	wmCommand        = 0x0111
	wmTimer          = 0x0113
	wmCtlColorEdit   = 0x0133
	wmCtlColorStatic = 0x0138
	wmMouseMove      = 0x0200
	wmMouseLeave     = 0x02A3
	wmAppLog         = 0x8001
	wmAppOpDone      = 0x8002

	wsOverlapped   = 0x00000000
	wsCaption      = 0x00C00000
	wsSysMenu      = 0x00080000
	wsMinimizeBox  = 0x00020000
	wsVisible      = 0x10000000
	wsChild        = 0x40000000
	wsTabStop      = 0x00010000
	wsVScroll      = 0x00200000
	wsClipChildren = 0x02000000

	bsOwnerDraw   = 0x0000000B
	esMultiline   = 0x0004
	esAutoVScroll = 0x0040
	esReadOnly    = 0x0800
	emSetSel      = 0x00B1
	emScrollCaret = 0x00B7

	dtLeft        = 0x00000000
	dtCenter      = 0x00000001
	dtRight       = 0x00000002
	dtVCenter     = 0x00000004
	dtSingleLine  = 0x00000020
	dtNoPrefix    = 0x00000800
	dtEndEllipsis = 0x00008000

	odsSelected = 0x0001
	odsDisabled = 0x0004

	tmeLeave    = 0x00000002
	psSolid     = 0
	nullPen     = 8
	transparent = 1
	srcCopy     = 0x00CC0020

	swHide       = 0
	swShowNormal = 1
	swShow       = 5

	idcArrow       = 32512
	imageIcon      = 1
	lrDefaultColor = 0x0000
	diNormal       = 0x0003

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

	timerIDAutoTrigger = 1
	timerIDAutoClose   = 2

	// Control IDs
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
	idEditLog      = 1050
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

type logFontW struct {
	LfHeight         int32
	LfWidth          int32
	LfEscapement     int32
	LfOrientation    int32
	LfWeight         int32
	LfItalic         byte
	LfUnderline      byte
	LfStrikeOut      byte
	LfCharSet        byte
	LfOutPrecision   byte
	LfClipPrecision  byte
	LfQuality        byte
	LfPitchAndFamily byte
	LfFaceName       [32]uint16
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
		chkBorder:     rgb(148, 163, 184),
		chkHoverBg:    rgb(241, 245, 249),
	}
}

type liveTelemetry struct {
	driverRunning  bool
	driverRegFound bool
	verMaj         uint32
	verMin         uint32
	verPat         uint32
	activeVols     int
	totalVols      int
	usedBytes      uint64
	budgetBytes    uint64
	dirtyBytes     uint64
	flagsUnion     uint32
}

type guiApp struct {
	hwnd             uintptr
	hInstance        uintptr
	dpi              int32
	lang             string
	pal              uiPalette
	str              uiStrings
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
	powerMode       uint32 // 0=Auto, 1=Performance(15s), 2=SafeDesktop(3s)
	optSecondaryHDD bool
	optTestSigning  bool
	optForceAll     bool

	detectedDrives []string
	offlineTarget  string
	targetInfo     OfflineTargetInfo

	// Hover tracking map[ctlID]bool
	hovered map[int32]bool

	// Child handles (100% owner-drawn except multiline EDIT log)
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
	hEditLog      uintptr
	hBtnGitHub    uintptr

	// GDI resources
	fontHeroTitle uintptr
	fontHeroSub   uintptr
	fontSection   uintptr
	fontBody      uintptr
	fontBodyBold  uintptr
	fontSmall     uintptr
	fontSmallBold uintptr
	fontMono      uintptr
	brushBg       uintptr
	brushLogBg    uintptr
	hIconBig      uintptr
	hIconSmall    uintptr
	hIconHero     uintptr

	logMu    sync.Mutex
	logQueue []string
	logText  strings.Builder
	logFile  *os.File
}

var activeGUI *guiApp

func (a *guiApp) s(px int32) int32 {
	return int32(math.Round(float64(px) * float64(a.dpi) / 96.0))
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
	osName := "Windows 10"
	if buildNum >= 22000 {
		osName = "Windows 11"
	} else if prod, ok := regReadString(hkeyLocalMachine, cv, "ProductName"); ok && prod != "" {
		osName = prod
	}
	if dispVer != "" {
		osName += " " + dispVer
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

func runQuietCmd(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{
		HideWindow:    true,
		CreationFlags: 0x08000000,
	}
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

func createFont(face string, ptHeight int32, weight int32, dpi int32) uintptr {
	var lf logFontW
	lf.LfHeight = -int32(math.Round(float64(ptHeight) * float64(dpi) / 72.0))
	lf.LfWeight = weight
	lf.LfCharSet = 1 // DEFAULT_CHARSET
	lf.LfQuality = 5 // CLEARTYPE_QUALITY
	u := syscall.StringToUTF16(face)
	copy(lf.LfFaceName[:], u)
	h, _, _ := procCreateFontIndirectW.Call(uintptr(unsafe.Pointer(&lf)))
	return h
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
		return st
	}
	defer cli.Close()

	gs, gerr := cli.GetGlobalStatus()
	if gerr != nil {
		return st
	}
	st.driverRunning = true
	st.verMaj = gs.VersionMajor
	st.verMin = gs.VersionMinor
	st.verPat = gs.VersionPatch
	st.usedBytes = gs.TotalCacheUsedBytes
	st.budgetBytes = gs.TotalCacheBudgetBytes
	st.dirtyBytes = gs.TotalDirtyBytes

	if vols, verr := cli.ListVolumes(); verr == nil {
		st.totalVols = len(vols)
		for _, v := range vols {
			st.flagsUnion |= v.Flags
			if (v.Flags & ioctl.VolFlagCachingActive) != 0 {
				st.activeVols++
			}
		}
	}
	return st
}

func (a *guiApp) rescanOfflineDrives(preserve string) {
	a.detectedDrives = peinject.AutoDetectWindowsTargets()
	if preserve != "" {
		a.offlineTarget = ExtractTargetPath(preserve)
	} else if a.offlineTarget == "" && len(a.detectedDrives) > 0 {
		pick := a.detectedDrives[0]
		if !a.inWinPE {
			sysDrive := strings.ToUpper(filepath.VolumeName(os.Getenv("SystemRoot")))
			for _, d := range a.detectedDrives {
				if !strings.EqualFold(d, sysDrive) {
					pick = d
					break
				}
			}
		}
		a.offlineTarget = pick
	}
	a.targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
}

func (a *guiApp) initResources(hwnd uintptr) {
	if procGetDpiForWindow.Find() == nil {
		if d, _, _ := procGetDpiForWindow.Call(hwnd); d >= 96 && d <= 480 {
			a.dpi = int32(d)
		}
	}
	a.rebuildFonts()
	a.brushBg, _, _ = procCreateSolidBrush.Call(uintptr(a.pal.bg))
	a.brushLogBg, _, _ = procCreateSolidBrush.Call(uintptr(a.pal.logBg))
}

func (a *guiApp) rebuildFonts() {
	for _, h := range []uintptr{
		a.fontHeroTitle, a.fontHeroSub, a.fontSection, a.fontBody,
		a.fontBodyBold, a.fontSmall, a.fontSmallBold, a.fontMono,
	} {
		if h != 0 {
			procDeleteObject.Call(h)
		}
	}
	uiFont := UIFontForLang(a.lang)
	a.fontHeroTitle = createFont("Segoe UI", 16, 700, a.dpi)
	a.fontHeroSub = createFont(uiFont, 9, 400, a.dpi)
	a.fontSection = createFont(uiFont, 10, 600, a.dpi)
	a.fontBody = createFont(uiFont, 9, 400, a.dpi)
	a.fontBodyBold = createFont(uiFont, 9, 600, a.dpi)
	a.fontSmall = createFont(uiFont, 8, 400, a.dpi)
	a.fontSmallBold = createFont(uiFont, 8, 600, a.dpi)
	a.fontMono = createFont("Consolas", 9, 400, a.dpi)
}

func (a *guiApp) cleanupGDI() {
	for _, h := range []uintptr{
		a.fontHeroTitle, a.fontHeroSub, a.fontSection, a.fontBody,
		a.fontBodyBold, a.fontSmall, a.fontSmallBold, a.fontMono,
		a.brushBg, a.brushLogBg,
	} {
		if h != 0 {
			procDeleteObject.Call(h)
		}
	}
}

func (a *guiApp) createControls(hwnd uintptr) {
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

	// Action Bar (total 624px aligned to x=18..642)
	a.hBtnInstall = makeOwnerBtn(idBtnInstall, 18, 466, 194, 40)
	a.hBtnUninstall = makeOwnerBtn(idBtnUninstall, 220, 466, 134, 40)
	a.hBtnDiagnose = makeOwnerBtn(idBtnDiagnose, 362, 466, 136, 40)
	a.hBtnClose = makeOwnerBtn(idBtnClose, 506, 466, 136, 40)

	// Borderless Multiline Read-Only Log Console inside rounded card frame
	a.hEditLog, _, _ = procCreateWindowExW.Call(
		0,
		uintptr(unsafe.Pointer(utf16Ptr("EDIT"))),
		uintptr(unsafe.Pointer(utf16Ptr(""))),
		uintptr(wsChild|wsVisible|wsVScroll|esMultiline|esReadOnly|esAutoVScroll),
		uintptr(a.s(26)), uintptr(a.s(524)), uintptr(a.s(608)), uintptr(a.s(88)),
		hwnd, uintptr(idEditLog), a.hInstance, 0,
	)
	procSendMessageW.Call(a.hEditLog, wmSetFont, a.fontMono, 1)
	if a.pal.dark && procSetWindowTheme.Find() == nil {
		procSetWindowTheme.Call(a.hEditLog, uintptr(unsafe.Pointer(utf16Ptr("DarkMode_Explorer"))), 0)
	}

	// Footer GitHub Link
	a.hBtnGitHub = makeOwnerBtn(idBtnGitHub, 444, 624, 198, 22)

	a.layoutModeControls()

	if a.inWinPE {
		a.pushLog(a.str.logReadyWinPE)
	} else {
		a.pushLog(a.str.logReadyLive)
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
		a.initResources(hwnd)
		a.createControls(hwnd)
		return 0

	case wmEraseBkgnd:
		return 1 // Handled via double-buffered WM_PAINT

	case wmPaint:
		a.onPaint(hwnd)
		return 0

	case wmCtlColorEdit, wmCtlColorStatic:
		if lParam == a.hEditLog {
			hdc := wParam
			procSetTextColor.Call(hdc, uintptr(a.pal.logText))
			procSetBkColor.Call(hdc, uintptr(a.pal.logBg))
			return a.brushLogBg
		}
		return a.brushBg

	case wmDrawItem:
		dis := *(**drawItemStruct)(unsafe.Pointer(&lParam))
		a.onDrawItem(dis)
		return 1

	case wmCommand:
		id := int32(wParam & 0xFFFF)
		code := uint16((wParam >> 16) & 0xFFFF)
		if code == 0 { // BN_CLICKED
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
			if wParam == 0 && lParam == 1 {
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
		procPostQuitMessage.Call(uintptr(a.exitCode))
		return 0
	}

	ret, _, _ := procDefWindowProcW.Call(hwnd, msg, wParam, lParam)
	return ret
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

	for _, line := range batch {
		if a.logText.Len() > 0 {
			a.logText.WriteString("\r\n")
		}
		a.logText.WriteString(line)
	}
	full := a.logText.String()
	procSetWindowTextW.Call(a.hEditLog, uintptr(unsafe.Pointer(utf16Ptr(full))))
	endPos := uintptr(len(full) + 16)
	procSendMessageW.Call(a.hEditLog, emSetSel, endPos, endPos)
	procSendMessageW.Call(a.hEditLog, emScrollCaret, 0, 0)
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
	a.targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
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
	a.rebuildFonts()
	procSetWindowTextW.Call(a.hwnd, uintptr(unsafe.Pointer(utf16Ptr(a.str.winTitle))))
	procSendMessageW.Call(a.hEditLog, wmSetFont, a.fontMono, 1)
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
		procCoInitializeEx.Call(0, 2)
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
		targetInfo = InspectOfflineTarget(a.offlineTarget, a.installerMachine)
		a.targetInfo = targetInfo
		if err := targetInfo.ValidateForInjectLocalized(str); err != nil {
			a.pushLog("[!] " + err.Error())
			a.showPopup(str.popupErrTitle, err.Error(), mbOK|mbIconError)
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
			_, _ = runQuietCmd("sc.exe", "stop", peinject.UserService)
			time.Sleep(350 * time.Millisecond)

			rep, ierr := peinject.InstallLive(opts)
			if ierr != nil {
				opErr = ierr
				a.pushLog(fmt.Sprintf(str.logLiveFail, ierr))
				return
			}
			for _, w := range rep.Warnings {
				a.pushLog("[!] " + w)
			}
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
				a.pushLog(fmt.Sprintf(str.logOfflineFail, ierr))
				return
			}
			for _, w := range rep.Warnings {
				a.pushLog("[!] " + w)
			}
			a.pushLog("[+] " + str.logOfflineDone)
		}
	}()
}

func (a *guiApp) startUninstallOrRemove() {
	if a.busy {
		return
	}
	isOffline := a.isOfflineMode
	cleanTarget := ExtractTargetPath(a.offlineTarget)
	str := a.str

	if isOffline {
		info := InspectOfflineTarget(cleanTarget, a.installerMachine)
		if !info.HasSystemHive {
			msg := fmt.Sprintf(str.errMissingHive, cleanTarget)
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
			if cli, oerr := ioctl.Open(); oerr == nil {
				if vols, lerr := cli.ListVolumes(); lerr == nil {
					for _, v := range vols {
						if (v.Flags & ioctl.VolFlagCachingActive) != 0 {
							_ = cli.FlushVolume(v.VolumeID, true)
						}
					}
				}
				_ = cli.Close()
			}
			if _, uerr := peinject.UninstallLive(a.cli.DisableTestSigning); uerr != nil {
				opErr = uerr
				a.pushLog(fmt.Sprintf(str.logUninstallFail, uerr))
				return
			}
			a.pushLog("[+] " + str.logUninstallDone)
		} else {
			a.pushLog(fmt.Sprintf(str.logRemovingOffline, cleanTarget))
			uopts := peinject.InjectOptions{
				TargetRoot:      cleanTarget,
				DisableTestSign: a.cli.DisableTestSigning && IsDriveRootPath(cleanTarget),
			}
			if _, uerr := peinject.UninjectOffline(uopts); uerr != nil {
				opErr = uerr
				a.pushLog(fmt.Sprintf(str.logRemoveFail, uerr))
				return
			}
			a.pushLog("[+] " + fmt.Sprintf(str.logRemoveDone, cleanTarget))
		}
	}()
}

func (a *guiApp) runDiagnostics() {
	a.refreshAllStatus()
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
	if cli, err := ioctl.Open(); err == nil {
		defer cli.Close()
		if vols, lerr := cli.ListVolumes(); lerr == nil {
			for _, v := range vols {
				a.pushLog(fmt.Sprintf(a.str.logDiagVolFmt,
					v.DiskNumber, v.PartitionNumber,
					float64(v.CacheUsedBytes)/(1024*1024),
					v.ReadHits, v.WriteAbsorbed, v.DeferWriteMs,
				))
			}
		}
	}
}

// ---------- Double-Buffered Main Window Painting (ChronoTrident Fluent Craftsmanship) ----------

func (a *guiApp) onPaint(hwnd uintptr) {
	var ps paintStruct
	hdc, _, _ := procBeginPaint.Call(hwnd, uintptr(unsafe.Pointer(&ps)))
	defer procEndPaint.Call(hwnd, uintptr(unsafe.Pointer(&ps)))

	var rc rect
	procGetClientRect.Call(hwnd, uintptr(unsafe.Pointer(&rc)))
	w, h := rc.Right-rc.Left, rc.Bottom-rc.Top
	if w <= 0 || h <= 0 {
		return
	}

	memDC, _, _ := procCreateCompatibleDC.Call(hdc)
	memBmp, _, _ := procCreateCompatibleBitmap.Call(hdc, uintptr(w), uintptr(h))
	oldBmp, _, _ := procSelectObject.Call(memDC, memBmp)

	// Window canvas
	fillSolidRect(memDC, rc, a.pal.bg)

	// 1. Hero Header Banner (y = 0..86)
	a.drawHeroBanner(memDC, w)

	// 2. Environment & Accelerator Status Card (x = 18..642, y = 98..244)
	a.drawStatusCard(memDC)

	// 3. Deployment Mode & Options Card (x = 18..642, y = 256..454)
	a.drawDeploymentCard(memDC)

	// 4. Console Card Frame (x = 18..642, y = 518..618)
	a.drawCard(memDC, a.s(18), a.s(518), a.s(642), a.s(618), a.pal.logBg, a.pal.cardBorder, a.s(8))

	// 5. Footer Text (x = 20..440, y = 624..646)
	drawLabel(memDC, a.fontSmall, a.pal.textMuted, a.str.footerHint,
		rect{a.s(20), a.s(624), a.s(442), a.s(646)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)

	procBitBlt.Call(hdc, 0, 0, uintptr(w), uintptr(h), memDC, 0, 0, srcCopy)
	procSelectObject.Call(memDC, oldBmp)
	procDeleteObject.Call(memBmp)
	procDeleteDC.Call(memDC)
}

func (a *guiApp) drawHeroBanner(hdc uintptr, clientW int32) {
	heroH := a.s(86)
	// Smooth horizontal obsidian-to-deep-cobalt gradient (#0B1120 -> #132F56)
	steps := int32(48)
	bandW := (clientW + steps - 1) / steps
	for i := int32(0); i < steps; i++ {
		t := float64(i) / float64(steps-1)
		r := uint8(11 + t*8)
		g := uint8(17 + t*30)
		b := uint8(32 + t*54)
		x0 := i * bandW
		x1 := x0 + bandW + 1
		if x1 > clientW {
			x1 = clientW
		}
		fillSolidRect(hdc, rect{x0, 0, x1, heroH}, rgb(r, g, b))
	}
	// Signature Anertia 2px phase-transition accent hairline (International Orange -> Cobalt)
	splitX := a.s(220)
	fillSolidRect(hdc, rect{0, heroH - a.s(2), splitX, heroH}, a.pal.orangeAccent)
	fillSolidRect(hdc, rect{splitX, heroH - a.s(2), clientW, heroH}, rgb(32, 168, 245))

	// Bespoke anti-aliased Anertia Emblem on left (46x46)
	if a.hIconHero != 0 {
		procDrawIconEx.Call(hdc, uintptr(a.s(20)), uintptr(a.s(20)), a.hIconHero, uintptr(a.s(46)), uintptr(a.s(46)), 0, 0, diNormal)
	} else {
		a.drawVectorEmblemFallback(hdc, a.s(20), a.s(20), a.s(46))
	}

	// Brand Title
	drawLabel(hdc, a.fontHeroTitle, rgb(255, 255, 255), "Anertia",
		rect{a.s(78), a.s(15), a.s(186), a.s(46)}, dtLeft|dtVCenter|dtSingleLine)

	// Version & Architecture Glass Pill
	badgeTxt := fmt.Sprintf("v%s  •  %s", appVersion, FormatPEMachine(a.installerMachine))
	pillRect := rect{a.s(176), a.s(21), a.s(306), a.s(42)}
	a.drawCard(hdc, pillRect.Left, pillRect.Top, pillRect.Right, pillRect.Bottom, rgb(22, 54, 98), rgb(64, 156, 232), a.s(10))
	drawLabel(hdc, a.fontSmallBold, rgb(196, 232, 255), badgeTxt, pillRect, dtCenter|dtVCenter|dtSingleLine|dtEndEllipsis)

	// Localized Subtitle
	drawLabel(hdc, a.fontHeroSub, rgb(186, 212, 240), a.str.heroSubtitle,
		rect{a.s(78), a.s(48), a.s(530), a.s(72)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
}

func (a *guiApp) drawVectorEmblemFallback(hdc uintptr, x, y, size int32) {
	a.drawCard(hdc, x, y, x+size, y+size, rgb(14, 24, 46), rgb(64, 156, 232), size/4)
	cx := x + size/2
	penW := a.s(2)
	if penW < 1 {
		penW = 1
	}
	pen, _, _ := procCreatePen.Call(psSolid, uintptr(penW), uintptr(a.pal.orangeAccent))
	oldP, _, _ := procSelectObject.Call(hdc, pen)
	moveLine(hdc, cx, y+size*18/100, cx, y+size*82/100)
	procSelectObject.Call(hdc, oldP)
	procDeleteObject.Call(pen)
}

func (a *guiApp) drawStatusCard(hdc uintptr) {
	a.drawCard(hdc, a.s(18), a.s(98), a.s(642), a.s(244), a.pal.cardBg, a.pal.cardBorder, a.s(10))

	secTitle := a.str.secStatus
	if a.isOfflineMode {
		secTitle = a.str.secOfflineInfo
	}
	drawLabel(hdc, a.fontSection, a.pal.textPrimary, secTitle,
		rect{a.s(32), a.s(108), a.s(360), a.s(132)}, dtLeft|dtVCenter|dtSingleLine)

	// Privilege / Mode Pill Badge (next to Refresh button)
	badgeBg, badgeTxtCol, badgeDot, badgeText := a.pal.amberBg, a.pal.amberText, a.pal.amberDot, a.str.badgeStdUser
	badgeLeft := a.s(384)
	if a.inWinPE {
		badgeBg, badgeTxtCol, badgeDot, badgeText = a.pal.blueBg, a.pal.blueText, a.pal.blueDot, a.str.badgeWinPE
		badgeLeft = a.s(438)
	} else if a.isAdmin {
		badgeBg, badgeTxtCol, badgeDot, badgeText = a.pal.greenBg, a.pal.greenText, a.pal.greenDot, a.str.badgeAdmin
		badgeLeft = a.s(452)
	}
	badgeRect := rect{badgeLeft, a.s(109), a.s(566), a.s(131)}
	a.drawCard(hdc, badgeRect.Left, badgeRect.Top, badgeRect.Right, badgeRect.Bottom, badgeBg, badgeBg, a.s(10))
	drawDot(hdc, badgeRect.Left+a.s(11), (badgeRect.Top+badgeRect.Bottom)/2, a.s(3), badgeDot)
	drawLabel(hdc, a.fontSmall, badgeTxtCol, badgeText,
		rect{badgeRect.Left + a.s(19), badgeRect.Top, badgeRect.Right - a.s(6), badgeRect.Bottom}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)

	// OS + Architecture info row
	drawLabel(hdc, a.fontSmall, a.pal.textMuted, a.str.lblOS+":",
		rect{a.s(32), a.s(138), a.s(98), a.s(158)}, dtLeft|dtVCenter|dtSingleLine)
	drawLabel(hdc, a.fontBodyBold, a.pal.textPrimary, a.osDisplayName,
		rect{a.s(98), a.s(138), a.s(364), a.s(158)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)

	drawLabel(hdc, a.fontSmall, a.pal.textMuted, a.str.lblArch+":",
		rect{a.s(372), a.s(138), a.s(448), a.s(158)}, dtLeft|dtVCenter|dtSingleLine)
	drawLabel(hdc, a.fontBodyBold, a.pal.textPrimary, a.archDisplayName,
		rect{a.s(448), a.s(138), a.s(628), a.s(158)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)

	// Hairline divider
	fillSolidRect(hdc, rect{a.s(32), a.s(165), a.s(628), a.s(166)}, a.pal.divider)

	if !a.isOfflineMode {
		// 2x2 Live Telemetry Grid
		engDot, engVal := a.pal.grayDot, a.str.stNotInstalled
		if a.liveStat.driverRunning {
			engDot = a.pal.greenDot
			engVal = fmt.Sprintf(a.str.stActiveFmt, a.liveStat.verMaj, a.liveStat.verMin, a.liveStat.verPat)
		} else if a.liveStat.driverRegFound {
			engDot = a.pal.amberDot
			engVal = a.str.stPendingReboot
		}

		cacheDot, cacheVal := a.pal.grayDot, a.str.stStandby
		if a.liveStat.driverRunning && a.liveStat.activeVols > 0 {
			cacheDot = a.pal.greenDot
			cacheVal = fmt.Sprintf(a.str.stDrivesFmt,
				a.liveStat.activeVols,
				float64(a.liveStat.usedBytes)/(1024*1024*1024),
				float64(a.liveStat.budgetBytes)/(1024*1024*1024),
			)
		}

		pwrDot, pwrVal := a.pal.grayDot, a.str.stPwrAuto
		if a.liveStat.driverRunning {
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

		bootDot, bootVal := a.pal.grayDot, a.str.stBootReady
		if a.liveStat.driverRunning {
			if (a.liveStat.flagsUnion & ioctl.VolFlagEarlyHotPackLoaded) != 0 {
				bootDot, bootVal = a.pal.greenDot, a.str.stBootHotPack
			} else if (a.liveStat.flagsUnion & ioctl.VolFlagCowLogAttached) != 0 {
				bootDot, bootVal = a.pal.greenDot, a.str.stBootJournal
			}
		}

		a.drawStatusItem(hdc, a.s(32), a.s(174), a.s(286), a.str.itemEngine, engVal, engDot)
		a.drawStatusItem(hdc, a.s(342), a.s(174), a.s(286), a.str.itemCachePool, cacheVal, cacheDot)
		a.drawStatusItem(hdc, a.s(32), a.s(208), a.s(286), a.str.itemPowerSafety, pwrVal, pwrDot)
		a.drawStatusItem(hdc, a.s(342), a.s(208), a.s(286), a.str.itemBootAccel, bootVal, bootDot)
	} else {
		// 2x2 Offline Target Verification Grid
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

		a.drawStatusItem(hdc, a.s(32), a.s(174), a.s(286), a.str.itemTargetVol, tgtVal, tgtDot)
		a.drawStatusItem(hdc, a.s(342), a.s(174), a.s(286), a.str.itemArchGuard, archVal, archDot)
		a.drawStatusItem(hdc, a.s(32), a.s(208), a.s(286), a.str.itemSysRegistry, regVal, regDot)
		a.drawStatusItem(hdc, a.s(342), a.s(208), a.s(286), a.str.itemDeployType, modeVal, modeDot)
	}
}

func (a *guiApp) drawDeploymentCard(hdc uintptr) {
	a.drawCard(hdc, a.s(18), a.s(256), a.s(642), a.s(454), a.pal.cardBg, a.pal.cardBorder, a.s(10))

	// Mode Segmented Control Track (y = 268..300)
	a.drawCard(hdc, a.s(32), a.s(268), a.s(628), a.s(300), a.pal.segTrack, a.pal.segTrackBdr, a.s(8))

	pwrTrackTop := int32(310)
	if a.isOfflineMode {
		// Target Path Row label
		drawLabel(hdc, a.fontBodyBold, a.pal.textPrimary, a.str.lblTargetDrive,
			rect{a.s(32), a.s(310), a.s(118), a.s(338)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
		pwrTrackTop = 348
	}

	// Power Protection Segmented Track
	drawLabel(hdc, a.fontBodyBold, a.pal.textPrimary, a.str.lblPowerProfile,
		rect{a.s(32), a.s(pwrTrackTop), a.s(152), a.s(pwrTrackTop + 30)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
	a.drawCard(hdc, a.s(156), a.s(pwrTrackTop), a.s(628), a.s(pwrTrackTop+30), a.pal.segTrack, a.pal.segTrackBdr, a.s(7))

	// Concise Power Profile description in Live mode
	if !a.isOfflineMode {
		desc := a.str.pwrDescAuto
		if a.powerMode == PowerModeAggressive {
			desc = a.str.pwrDescPerf
		} else if a.powerMode == PowerModeSafeDesktop {
			desc = a.str.pwrDescSafe
		}
		drawLabel(hdc, a.fontSmall, a.pal.textMuted, desc,
			rect{a.s(158), a.s(343), a.s(628), a.s(361)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
	}
}

func (a *guiApp) drawStatusItem(hdc uintptr, x, y, w int32, label, val string, dotColor uint32) {
	cy := y + a.s(12)
	drawDot(hdc, x+a.s(5), cy, a.s(4), dotColor)
	split := w * 46 / 100
	drawLabel(hdc, a.fontBody, a.pal.textMuted, label,
		rect{x + a.s(16), y, x + split, y + a.s(24)}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
	drawLabel(hdc, a.fontBodyBold, a.pal.textPrimary, val,
		rect{x + split + a.s(4), y, x + w, y + a.s(24)}, dtRight|dtVCenter|dtSingleLine|dtEndEllipsis)
}

// ---------- 100% Owner-Drawn Fluent Controls (Zero Classic Win95 Widgets) ----------

func (a *guiApp) onDrawItem(dis *drawItemStruct) {
	rc := dis.RcItem
	w, h := rc.Right-rc.Left, rc.Bottom-rc.Top
	if w <= 0 || h <= 0 {
		return
	}

	memDC, _, _ := procCreateCompatibleDC.Call(dis.HDC)
	memBmp, _, _ := procCreateCompatibleBitmap.Call(dis.HDC, uintptr(w), uintptr(h))
	oldBmp, _, _ := procSelectObject.Call(memDC, memBmp)

	local := rect{0, 0, w, h}
	id := int32(dis.CtlID)
	pressed := (dis.ItemState & odsSelected) != 0
	disabled := (dis.ItemState & odsDisabled) != 0
	hover := a.hovered[id] && !disabled

	switch id {
	case idBtnLang:
		// Translucent glass language switcher on Hero banner
		bg := rgb(20, 56, 104)
		border := rgb(72, 158, 228)
		if pressed {
			bg = rgb(14, 42, 82)
		} else if hover {
			bg = rgb(28, 72, 132)
		}
		fillSolidRect(memDC, local, rgb(18, 44, 80))
		a.drawCard(memDC, 0, 0, w, h, bg, border, a.s(7))
		drawLabel(memDC, a.fontSmallBold, rgb(235, 246, 255), a.str.langButtonText, local, dtCenter|dtVCenter|dtSingleLine)

	case idBtnRefresh:
		fillSolidRect(memDC, local, a.pal.cardBg)
		a.drawSecondaryButton(memDC, local, a.str.btnRefresh, a.fontSmall, hover, pressed, disabled, a.s(6))

	case idSegLive, idSegOffline:
		active := (id == idSegLive && !a.isOfflineMode) || (id == idSegOffline && a.isOfflineMode)
		lbl := a.str.modeLiveTab
		if id == idSegOffline {
			lbl = a.str.modeOfflineTab
		}
		a.drawSegmentPill(memDC, local, lbl, active, hover, disabled, a.s(6), a.fontBodyBold, a.fontBody)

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
		a.drawSegmentPill(memDC, local, lbl, active, hover, disabled, a.s(5), a.fontSmallBold, a.fontSmall)

	case idBtnTarget:
		fillSolidRect(memDC, local, a.pal.cardBg)
		bg := a.pal.secBtnBg
		border := a.pal.secBtnBorder
		if hover {
			bg = a.pal.secBtnHover
			border = a.pal.accent
		} else if pressed {
			bg = a.pal.secBtnPressed
		}
		a.drawCard(memDC, 0, 0, w, h, bg, border, a.s(7))
		txt := a.str.stNoneSelected
		if a.offlineTarget != "" {
			txt = a.offlineTarget
			if a.targetInfo.HasNtoskrnl {
				txt = fmt.Sprintf("%s  ·  Windows %s", a.offlineTarget, FormatPEMachine(a.targetInfo.TargetMachine))
			}
		}
		drawLabel(memDC, a.fontBodyBold, a.pal.textPrimary, txt, rect{a.s(10), 0, w - a.s(26), h}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
		drawLabel(memDC, a.fontSmall, a.pal.textMuted, "▾", rect{w - a.s(24), 0, w - a.s(6), h}, dtCenter|dtVCenter|dtSingleLine)

	case idBtnBrowse, idBtnRescan:
		fillSolidRect(memDC, local, a.pal.cardBg)
		lbl := a.str.btnBrowse
		if id == idBtnRescan {
			lbl = a.str.btnRescan
		}
		a.drawSecondaryButton(memDC, local, lbl, a.fontSmallBold, hover, pressed, disabled, a.s(7))

	case idChkSecondary, idChkTestSign, idChkForceAll:
		checked, lbl := a.checkboxInfo(id)
		a.drawFluentCheckbox(memDC, local, checked, hover, disabled, lbl)

	case idBtnInstall:
		fillSolidRect(memDC, local, a.pal.bg)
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
		a.drawCard(memDC, 0, 0, w, h, bg, bg, a.s(8))
		lbl := a.str.btnInstall
		if a.isOfflineMode {
			lbl = a.str.btnInjectOffline
		} else if a.liveStat.driverRunning || a.liveStat.driverRegFound {
			lbl = a.str.btnReinstall
		}
		drawLabel(memDC, a.fontBodyBold, txtCol, lbl, local, dtCenter|dtVCenter|dtSingleLine)

	case idBtnUninstall:
		fillSolidRect(memDC, local, a.pal.bg)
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
		a.drawCard(memDC, 0, 0, w, h, bg, border, a.s(8))
		lbl := a.str.btnUninstall
		if a.isOfflineMode {
			lbl = a.str.btnRemoveOffline
		}
		drawLabel(memDC, a.fontBodyBold, txtCol, lbl, local, dtCenter|dtVCenter|dtSingleLine)

	case idBtnDiagnose, idBtnClose:
		fillSolidRect(memDC, local, a.pal.bg)
		lbl := a.str.btnDiagnose
		if id == idBtnClose {
			lbl = a.str.btnClose
		}
		a.drawSecondaryButton(memDC, local, lbl, a.fontBodyBold, hover, pressed, disabled, a.s(8))

	case idBtnGitHub:
		fillSolidRect(memDC, local, a.pal.bg)
		col := a.pal.accent
		if hover {
			col = a.pal.accentHover
		}
		drawLabel(memDC, a.fontSmall, col, "GitHub: AotianNeo/Anertia ↗", local, dtRight|dtVCenter|dtSingleLine)
	}

	procBitBlt.Call(dis.HDC, uintptr(rc.Left), uintptr(rc.Top), uintptr(w), uintptr(h), memDC, 0, 0, srcCopy)
	procSelectObject.Call(memDC, oldBmp)
	procDeleteObject.Call(memBmp)
	procDeleteDC.Call(memDC)
}

func (a *guiApp) drawSecondaryButton(hdc uintptr, rc rect, text string, font uintptr, hover, pressed, disabled bool, radius int32) {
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
	a.drawCard(hdc, 0, 0, rc.Right, rc.Bottom, bg, a.pal.secBtnBorder, radius)
	drawLabel(hdc, font, txtCol, text, rc, dtCenter|dtVCenter|dtSingleLine|dtEndEllipsis)
}

func (a *guiApp) drawSegmentPill(hdc uintptr, rc rect, text string, active, hover, disabled bool, radius int32, activeFont, idleFont uintptr) {
	fillSolidRect(hdc, rc, a.pal.segTrack)
	if active {
		a.drawCard(hdc, 0, 0, rc.Right, rc.Bottom, a.pal.segActiveBg, a.pal.segActiveBdr, radius)
		drawLabel(hdc, activeFont, a.pal.accent, text, rc, dtCenter|dtVCenter|dtSingleLine|dtEndEllipsis)
		return
	}
	if hover && !disabled {
		a.drawCard(hdc, 0, 0, rc.Right, rc.Bottom, a.pal.segHoverBg, a.pal.segHoverBg, radius)
	}
	col := a.pal.textMuted
	if disabled {
		col = a.pal.disabledText
	}
	drawLabel(hdc, idleFont, col, text, rc, dtCenter|dtVCenter|dtSingleLine|dtEndEllipsis)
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

func (a *guiApp) drawFluentCheckbox(hdc uintptr, rc rect, checked, hover, disabled bool, text string) {
	fillSolidRect(hdc, rc, a.pal.cardBg)
	if hover {
		a.drawCard(hdc, 0, 0, rc.Right, rc.Bottom, a.pal.chkHoverBg, a.pal.chkHoverBg, a.s(5))
	}

	boxSz := a.s(15)
	bx := a.s(4)
	by := (rc.Bottom - boxSz) / 2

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
	a.drawCard(hdc, bx, by, bx+boxSz, by+boxSz, boxFill, boxBorder, a.s(4))

	if checked {
		penW := a.s(2)
		if penW < 1 {
			penW = 1
		}
		pen, _, _ := procCreatePen.Call(psSolid, uintptr(penW), uintptr(rgb(255, 255, 255)))
		oldPen, _, _ := procSelectObject.Call(hdc, pen)
		p1x, p1y := bx+boxSz*22/100, by+boxSz*52/100
		p2x, p2y := bx+boxSz*43/100, by+boxSz*74/100
		p3x, p3y := bx+boxSz*80/100, by+boxSz*30/100
		moveLine(hdc, p1x, p1y, p2x, p2y)
		moveLine(hdc, p2x, p2y, p3x, p3y)
		procSelectObject.Call(hdc, oldPen)
		procDeleteObject.Call(pen)
	}

	txtCol := a.pal.textPrimary
	if disabled {
		txtCol = a.pal.disabledText
	}
	drawLabel(hdc, a.fontBody, txtCol, text,
		rect{bx + boxSz + a.s(9), 0, rc.Right - a.s(4), rc.Bottom}, dtLeft|dtVCenter|dtSingleLine|dtEndEllipsis)
}

func (a *guiApp) drawCard(hdc uintptr, x1, y1, x2, y2 int32, fillCol, borderCol uint32, radius int32) {
	brush, _, _ := procCreateSolidBrush.Call(uintptr(fillCol))
	pen, _, _ := procCreatePen.Call(psSolid, 1, uintptr(borderCol))
	oldB, _, _ := procSelectObject.Call(hdc, brush)
	oldP, _, _ := procSelectObject.Call(hdc, pen)
	procRoundRect.Call(hdc, uintptr(x1), uintptr(y1), uintptr(x2), uintptr(y2), uintptr(radius), uintptr(radius))
	procSelectObject.Call(hdc, oldB)
	procSelectObject.Call(hdc, oldP)
	procDeleteObject.Call(brush)
	procDeleteObject.Call(pen)
}

func fillSolidRect(hdc uintptr, r rect, col uint32) {
	brush, _, _ := procCreateSolidBrush.Call(uintptr(col))
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&r)), brush)
	procDeleteObject.Call(brush)
}

func drawDot(hdc uintptr, cx, cy, rad int32, col uint32) {
	brush, _, _ := procCreateSolidBrush.Call(uintptr(col))
	nPen, _, _ := procGetStockObject.Call(nullPen)
	oldB, _, _ := procSelectObject.Call(hdc, brush)
	oldP, _, _ := procSelectObject.Call(hdc, nPen)
	procEllipse.Call(hdc, uintptr(cx-rad), uintptr(cy-rad), uintptr(cx+rad+1), uintptr(cy+rad+1))
	procSelectObject.Call(hdc, oldB)
	procSelectObject.Call(hdc, oldP)
	procDeleteObject.Call(brush)
}

func moveLine(hdc uintptr, x1, y1, x2, y2 int32) {
	procMoveToEx.Call(hdc, uintptr(x1), uintptr(y1), 0)
	procLineTo.Call(hdc, uintptr(x2), uintptr(y2))
}

func drawLabel(hdc, font uintptr, col uint32, text string, r rect, flags uint32) {
	oldF, _, _ := procSelectObject.Call(hdc, font)
	procSetBkMode.Call(hdc, transparent)
	procSetTextColor.Call(hdc, uintptr(col))
	u := syscall.StringToUTF16(text)
	if len(u) > 0 {
		procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(&u[0])), uintptr(len(u)-1), uintptr(unsafe.Pointer(&r)), uintptr(flags|dtNoPrefix))
	}
	procSelectObject.Call(hdc, oldF)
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
		procSetProcessDpiAwarenessCtx.Call(^uintptr(3)) // PerMonitorV2 (-4)
	} else if procSetProcessDPIAware.Find() == nil {
		procSetProcessDPIAware.Call()
	}

	if procInitCommonControlsEx.Find() == nil {
		icc := initCommonControlsEx{
			DwSize: uint32(unsafe.Sizeof(initCommonControlsEx{})),
			DwICC:  0x000040FF,
		}
		procInitCommonControlsEx.Call(uintptr(unsafe.Pointer(&icc)))
	}

	hInst, _, _ := procGetModuleHandleW.Call(0)
	dpi := int32(96)
	if procGetDpiForSystem.Find() == nil {
		if d, _, _ := procGetDpiForSystem.Call(); d >= 96 && d <= 480 {
			dpi = int32(d)
		}
	}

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

	// Load embedded multi-resolution PNG icon from .rsrc (RT_GROUP_ICON ID 1)
	app.hIconBig, _, _ = procLoadImageW.Call(hInst, 1, imageIcon, uintptr(app.s(32)), uintptr(app.s(32)), lrDefaultColor)
	app.hIconSmall, _, _ = procLoadImageW.Call(hInst, 1, imageIcon, uintptr(app.s(16)), uintptr(app.s(16)), lrDefaultColor)
	app.hIconHero, _, _ = procLoadImageW.Call(hInst, 1, imageIcon, uintptr(app.s(46)), uintptr(app.s(46)), lrDefaultColor)

	hCursor, _, _ := procLoadCursorW.Call(0, idcArrow)
	clsName := utf16Ptr("AnertiaFluentSetupWindow")

	wc := wndClassExW{
		CbSize:        uint32(unsafe.Sizeof(wndClassExW{})),
		Style:         0x0003, // CS_HREDRAW | CS_VREDRAW
		LpfnWndProc:   syscall.NewCallback(mainWndProc),
		HInstance:     hInst,
		HIcon:         app.hIconBig,
		HCursor:       hCursor,
		HbrBackground: 0,
		LpszClassName: clsName,
		HIconSm:       app.hIconSmall,
	}
	procRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc)))

	const (
		clientW = 660
		clientH = 652
	)
	style := uint32(wsOverlapped | wsCaption | wsSysMenu | wsMinimizeBox | wsClipChildren)
	wr := rect{0, 0, app.s(clientW), app.s(clientH)}
	if procAdjustWindowRectExForDpi.Find() == nil {
		procAdjustWindowRectExForDpi.Call(uintptr(unsafe.Pointer(&wr)), uintptr(style), 0, 0, uintptr(app.dpi))
	} else {
		procAdjustWindowRectEx.Call(uintptr(unsafe.Pointer(&wr)), uintptr(style), 0, 0)
	}
	winW := wr.Right - wr.Left
	winH := wr.Bottom - wr.Top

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
		uintptr(style),
		uintptr(posX), uintptr(posY), uintptr(winW), uintptr(winH),
		0, 0, hInst, 0,
	)
	if hwnd == 0 {
		os.Exit(1)
	}
	app.hwnd = hwnd

	// Apply Windows 11 DWM Dark Titlebar & Rounded Window Corners (silently skipped on older Win10 / WinPE)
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

	app.cleanupGDI()
	os.Exit(app.exitCode)
}
