//go:build windows

package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/peinject"
)

const appVersion = "1.1.0"

// Win32 control IDs (deterministic for both human interaction and UI automation)
const (
	idRadLive      = 101
	idRadOffline   = 102
	idCmbTarget    = 103
	idBtnBrowse    = 104
	idBtnScan      = 105
	idLblArch      = 106
	idCmbPower     = 107
	idChkNonSys    = 108
	idChkForceAll  = 109
	idChkTestSign  = 110
	idBtnInstall   = 111
	idBtnUninstall = 112
	idBtnStatus    = 113
	idBtnExit      = 114
	idEdtLog       = 115
	idLblLiveStat  = 116
	idLblTargetCap = 117
	idLblPowerCap  = 118
)

// Win32 constants
const (
	wsOverlapped   = 0x00000000
	wsCaption      = 0x00C00000
	wsSysMenu      = 0x00080000
	wsMinimizeBox  = 0x00020000
	wsClipChildren = 0x02000000
	wsVisible      = 0x10000000
	wsChild        = 0x40000000
	wsTabStop      = 0x00010000
	wsVScroll      = 0x00200000

	bsPushButton   = 0x00000000
	bsDefPushBtn   = 0x00000001
	bsAutoCheckBox = 0x00000003
	bsRadioButton  = 0x00000004

	cbsDropdown     = 0x0002
	cbsDropdownList = 0x0003
	cbsAutoHScroll  = 0x0040
	cbsHasStrings   = 0x0200

	esMultiline   = 0x0004
	esAutoVScroll = 0x0040
	esReadOnly    = 0x0800

	ssLeft = 0x00000000

	wmCreate         = 0x0001
	wmDestroy        = 0x0002
	wmSetFont        = 0x0030
	wmPaint          = 0x000F
	wmClose          = 0x0010
	wmCommand        = 0x0111
	wmTimer          = 0x0113
	wmCtlColorEdit   = 0x0133
	wmCtlColorStatic = 0x0138
	wmAppLog         = 0x8001
	wmAppOpDone      = 0x8002

	bmGetCheck   = 0x00F0
	bmSetCheck   = 0x00F1
	bstUnchecked = 0
	bstChecked   = 1

	cbAddString    = 0x0143
	cbResetContent = 0x014B
	cbGetCurSel    = 0x0147
	cbSetCurSel    = 0x014E
	cbGetLBText    = 0x0148
	cbGetLBTextLen = 0x0149
	cbnSelChange   = 1
	cbnEditChange  = 5

	emSetSel       = 0x00B1
	emReplaceSel   = 0x00C2
	emScrollCaret  = 0x00B7
	emSetLimitText = 0x00C5

	swShow       = 5
	swShowNormal = 1

	idcArrow      = 32512
	idiShield     = 32518
	idiApp        = 32512
	transparentBk = 1

	dtLeft       = 0x00000000
	dtCenter     = 0x00000001
	dtVCenter    = 0x00000004
	dtSingleLine = 0x00000020
	dtNoPrefix   = 0x00000800

	mbOK              = 0x00000000
	mbYesNo           = 0x00000004
	mbIconError       = 0x00000010
	mbIconInformation = 0x00000040
	mbIconWarning     = 0x00000030
	idYes             = 6

	spiGetWorkArea = 0x0030

	tokenQuery     = 0x0008
	tokenElevation = 20

	hkeyLocalMachine = syscall.Handle(0x80000002)
	keyRead          = 0x20019
	regDword         = 4

	bifReturnOnlyFSDirs = 0x00000001
	bifNewDialogStyle   = 0x00000040

	timerIDAutoTrigger = 1
	timerIDAutoClose   = 2
)

var (
	kernel32 = syscall.NewLazyDLL("kernel32.dll")
	user32   = syscall.NewLazyDLL("user32.dll")
	gdi32    = syscall.NewLazyDLL("gdi32.dll")
	advapi32 = syscall.NewLazyDLL("advapi32.dll")
	shell32  = syscall.NewLazyDLL("shell32.dll")
	ole32    = syscall.NewLazyDLL("ole32.dll")

	procGetModuleHandleW              = kernel32.NewProc("GetModuleHandleW")
	procGetCurrentProcess             = kernel32.NewProc("GetCurrentProcess")
	procMulDiv                        = kernel32.NewProc("MulDiv")
	procSetProcessDpiAwarenessContext = user32.NewProc("SetProcessDpiAwarenessContext")
	procSetProcessDPIAware            = user32.NewProc("SetProcessDPIAware")
	procGetDpiForSystem               = user32.NewProc("GetDpiForSystem")
	procRegisterClassExW              = user32.NewProc("RegisterClassExW")
	procCreateWindowExW               = user32.NewProc("CreateWindowExW")
	procDefWindowProcW                = user32.NewProc("DefWindowProcW")
	procShowWindow                    = user32.NewProc("ShowWindow")
	procUpdateWindow                  = user32.NewProc("UpdateWindow")
	procGetMessageW                   = user32.NewProc("GetMessageW")
	procTranslateMessage              = user32.NewProc("TranslateMessage")
	procDispatchMessageW              = user32.NewProc("DispatchMessageW")
	procIsDialogMessageW              = user32.NewProc("IsDialogMessageW")
	procPostQuitMessage               = user32.NewProc("PostQuitMessage")
	procPostMessageW                  = user32.NewProc("PostMessageW")
	procSendMessageW                  = user32.NewProc("SendMessageW")
	procSetWindowTextW                = user32.NewProc("SetWindowTextW")
	procGetWindowTextW                = user32.NewProc("GetWindowTextW")
	procGetWindowTextLengthW          = user32.NewProc("GetWindowTextLengthW")
	procEnableWindow                  = user32.NewProc("EnableWindow")
	procDestroyWindow                 = user32.NewProc("DestroyWindow")
	procLoadCursorW                   = user32.NewProc("LoadCursorW")
	procLoadIconW                     = user32.NewProc("LoadIconW")
	procMessageBoxW                   = user32.NewProc("MessageBoxW")
	procBeginPaint                    = user32.NewProc("BeginPaint")
	procEndPaint                      = user32.NewProc("EndPaint")
	procFillRect                      = user32.NewProc("FillRect")
	procFrameRect                     = user32.NewProc("FrameRect")
	procDrawTextW                     = user32.NewProc("DrawTextW")
	procGetClientRect                 = user32.NewProc("GetClientRect")
	procAdjustWindowRectEx            = user32.NewProc("AdjustWindowRectEx")
	procSystemParametersInfoW         = user32.NewProc("SystemParametersInfoW")
	procSetTimer                      = user32.NewProc("SetTimer")
	procKillTimer                     = user32.NewProc("KillTimer")

	procCreateFontIndirectW = gdi32.NewProc("CreateFontIndirectW")
	procCreateSolidBrush    = gdi32.NewProc("CreateSolidBrush")
	procDeleteObject        = gdi32.NewProc("DeleteObject")
	procSelectObject        = gdi32.NewProc("SelectObject")
	procSetBkMode           = gdi32.NewProc("SetBkMode")
	procSetBkColor          = gdi32.NewProc("SetBkColor")
	procSetTextColor        = gdi32.NewProc("SetTextColor")

	procOpenProcessToken    = advapi32.NewProc("OpenProcessToken")
	procGetTokenInformation = advapi32.NewProc("GetTokenInformation")
	procRegOpenKeyExW       = advapi32.NewProc("RegOpenKeyExW")
	procRegQueryValueExW    = advapi32.NewProc("RegQueryValueExW")
	procRegCloseKey         = advapi32.NewProc("RegCloseKey")

	procShellExecuteW        = shell32.NewProc("ShellExecuteW")
	procSHBrowseForFolderW   = shell32.NewProc("SHBrowseForFolderW")
	procSHGetPathFromIDListW = shell32.NewProc("SHGetPathFromIDListW")
	procCoInitializeEx       = ole32.NewProc("CoInitializeEx")
	procCoTaskMemFree        = ole32.NewProc("CoTaskMemFree")
)

type winRect struct {
	Left, Top, Right, Bottom int32
}

type wndClassExW struct {
	cbSize        uint32
	style         uint32
	lpfnWndProc   uintptr
	cbClsExtra    int32
	cbWndExtra    int32
	hInstance     syscall.Handle
	hIcon         syscall.Handle
	hCursor       syscall.Handle
	hbrBackground syscall.Handle
	lpszMenuName  *uint16
	lpszClassName *uint16
	hIconSm       syscall.Handle
}

type winMsg struct {
	hwnd    syscall.Handle
	message uint32
	_pad0   uint32
	wParam  uintptr
	lParam  uintptr
	time    uint32
	ptX     int32
	ptY     int32
	_pad1   uint32
}

type paintStruct struct {
	hdc         syscall.Handle
	fErase      int32
	rcPaint     winRect
	fRestore    int32
	fIncUpdate  int32
	rgbReserved [32]byte
	_pad        uint32
}

type logFontW struct {
	lfHeight         int32
	lfWidth          int32
	lfEscapement     int32
	lfOrientation    int32
	lfWeight         int32
	lfItalic         byte
	lfUnderline      byte
	lfStrikeOut      byte
	lfCharSet        byte
	lfOutPrecision   byte
	lfClipPrecision  byte
	lfQuality        byte
	lfPitchAndFamily byte
	lfFaceName       [32]uint16
}

type browseInfoW struct {
	hwndOwner      syscall.Handle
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

func rgb(r, g, b byte) uint32 {
	return uint32(r) | (uint32(g) << 8) | (uint32(b) << 16)
}

func u16Ptr(s string) *uint16 {
	p, err := syscall.UTF16PtrFromString(s)
	if err != nil {
		empty := uint16(0)
		return &empty
	}
	return p
}

type guiApp struct {
	hInst            syscall.Handle
	hwndMain         syscall.Handle
	dpi              int32
	inWinPE          bool
	isAdmin          bool
	installerMachine uint16
	hasEmbedded      bool
	embeddedSysBytes int64
	cli              CLIOptions
	exitCode         int

	// Swiss Minimalist GDI typography & palette resources
	fontWordmark syscall.Handle
	fontBadge    syscall.Handle
	fontSection  syscall.Handle
	fontBold     syscall.Handle
	fontUI       syscall.Handle
	fontSub      syscall.Handle
	fontMono     syscall.Handle

	brCanvas     syscall.Handle // #F4F4F0 warm Swiss gallery off-white
	brCard       syscall.Handle // #FFFFFF pure architectural white card
	brCardBorder syscall.Handle // #D4D4CE crisp 1px card border
	brObsidian   syscall.Handle // #0A0A0C header & telemetry console
	brTermHdr    syscall.Handle // #18181B console micro-header
	brTermBorder syscall.Handle // #27272A console hairline
	brOrange     syscall.Handle // #FF4F00 International Orange accent
	brCobalt     syscall.Handle // #2563EB Cobalt Blue accent

	// Child control handles
	hwndRadLive      syscall.Handle
	hwndRadOffline   syscall.Handle
	hwndLblLiveStat  syscall.Handle
	hwndLblTargetCap syscall.Handle
	hwndLblPowerCap  syscall.Handle
	hwndCmbTarget    syscall.Handle
	hwndBtnBrowse    syscall.Handle
	hwndBtnScan      syscall.Handle
	hwndLblArch      syscall.Handle
	hwndCmbPower     syscall.Handle
	hwndChkNonSys    syscall.Handle
	hwndChkForceAll  syscall.Handle
	hwndChkTestSign  syscall.Handle
	hwndBtnInstall   syscall.Handle
	hwndBtnUninstall syscall.Handle
	hwndBtnStatus    syscall.Handle
	hwndBtnExit      syscall.Handle
	hwndEdtLog       syscall.Handle

	isOfflineMode   bool
	hasArchMismatch bool
	busy            bool

	logMu    sync.Mutex
	logQueue []string
	logFile  *os.File
}

var app *guiApp

func (a *guiApp) scale(px int32) int32 {
	if a.dpi <= 0 {
		return px
	}
	return (px*a.dpi + 48) / 96
}

func detectWinPE() bool {
	var h syscall.Handle
	sub, _ := syscall.UTF16PtrFromString(`SYSTEM\CurrentControlSet\Control\MiniNT`)
	if r, _, _ := procRegOpenKeyExW.Call(uintptr(hkeyLocalMachine), uintptr(unsafe.Pointer(sub)), 0, keyRead, uintptr(unsafe.Pointer(&h))); r == 0 {
		procRegCloseKey.Call(uintptr(h))
		return true
	}
	sysRoot := strings.ToUpper(strings.TrimSpace(os.Getenv("SystemRoot")))
	return strings.HasPrefix(sysRoot, "X:")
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

	var elev uint32
	var retLen uint32
	r, _, _ := procGetTokenInformation.Call(
		uintptr(tok),
		tokenElevation,
		uintptr(unsafe.Pointer(&elev)),
		4,
		uintptr(unsafe.Pointer(&retLen)),
	)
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
	paramStr := strings.Join(quoted, " ")
	cwd, _ := os.Getwd()

	ret, _, _ := procShellExecuteW.Call(
		0,
		uintptr(unsafe.Pointer(u16Ptr("runas"))),
		uintptr(unsafe.Pointer(u16Ptr(exe))),
		uintptr(unsafe.Pointer(u16Ptr(paramStr))),
		uintptr(unsafe.Pointer(u16Ptr(cwd))),
		swShowNormal,
	)
	return ret > 32
}

func enablePerMonitorDPI() {
	if procSetProcessDpiAwarenessContext.Find() == nil {
		neg4 := ^uintptr(3) // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 (-4)
		if r, _, _ := procSetProcessDpiAwarenessContext.Call(neg4); r != 0 {
			return
		}
	}
	if procSetProcessDPIAware.Find() == nil {
		procSetProcessDPIAware.Call()
	}
}

func querySystemDPI() int32 {
	if procGetDpiForSystem.Find() == nil {
		if d, _, _ := procGetDpiForSystem.Call(); d >= 96 && d <= 480 {
			return int32(d)
		}
	}
	return 96
}

func createUIFont(face string, pt int32, weight int32, dpi int32) syscall.Handle {
	var lf logFontW
	h, _, _ := procMulDiv.Call(uintptr(pt), uintptr(dpi), 72)
	lf.lfHeight = -int32(h)
	lf.lfWeight = weight
	lf.lfCharSet = 1 // DEFAULT_CHARSET
	lf.lfQuality = 5 // CLEARTYPE_QUALITY
	u16, _ := syscall.UTF16FromString(face)
	for i := 0; i < len(u16) && i < len(lf.lfFaceName)-1; i++ {
		lf.lfFaceName[i] = u16[i]
	}
	f, _, _ := procCreateFontIndirectW.Call(uintptr(unsafe.Pointer(&lf)))
	return syscall.Handle(f)
}

func setCtrlFont(hwnd syscall.Handle, hFont syscall.Handle) {
	if hwnd != 0 && hFont != 0 {
		procSendMessageW.Call(uintptr(hwnd), wmSetFont, uintptr(hFont), 1)
	}
}

func setWindowText(hwnd syscall.Handle, text string) {
	if hwnd != 0 {
		procSetWindowTextW.Call(uintptr(hwnd), uintptr(unsafe.Pointer(u16Ptr(text))))
	}
}

func getWindowText(hwnd syscall.Handle) string {
	if hwnd == 0 {
		return ""
	}
	n, _, _ := procGetWindowTextLengthW.Call(uintptr(hwnd))
	buf := make([]uint16, int(n)+2)
	procGetWindowTextW.Call(uintptr(hwnd), uintptr(unsafe.Pointer(&buf[0])), uintptr(len(buf)))
	return syscall.UTF16ToString(buf)
}

func isChecked(hwnd syscall.Handle) bool {
	r, _, _ := procSendMessageW.Call(uintptr(hwnd), bmGetCheck, 0, 0)
	return r == bstChecked
}

func setChecked(hwnd syscall.Handle, checked bool) {
	v := uintptr(bstUnchecked)
	if checked {
		v = bstChecked
	}
	procSendMessageW.Call(uintptr(hwnd), bmSetCheck, v, 0)
}

func enableCtrl(hwnd syscall.Handle, en bool) {
	v := uintptr(0)
	if en {
		v = 1
	}
	procEnableWindow.Call(uintptr(hwnd), v)
}

func runQuietCmd(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{
		HideWindow:    true,
		CreationFlags: 0x08000000, // CREATE_NO_WINDOW
	}
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

func regReadDwordKey(subkey string, valueName string) (uint32, bool) {
	var h syscall.Handle
	r, _, _ := procRegOpenKeyExW.Call(
		uintptr(hkeyLocalMachine),
		uintptr(unsafe.Pointer(u16Ptr(subkey))),
		0,
		keyRead,
		uintptr(unsafe.Pointer(&h)),
	)
	if r != 0 {
		return 0, false
	}
	defer procRegCloseKey.Call(uintptr(h))

	var vtype uint32
	var val uint32
	sz := uint32(4)
	r2, _, _ := procRegQueryValueExW.Call(
		uintptr(h),
		uintptr(unsafe.Pointer(u16Ptr(valueName))),
		0,
		uintptr(unsafe.Pointer(&vtype)),
		uintptr(unsafe.Pointer(&val)),
		uintptr(unsafe.Pointer(&sz)),
	)
	if r2 != 0 || vtype != regDword {
		return 0, false
	}
	return val, true
}

func powerModeLabel(mode uint32) string {
	switch mode {
	case PowerModeAggressive:
		return "1 (Aggressive · 强制 15s 延迟写入合并)"
	case PowerModeSafeDesktop:
		return "2 (Safe Desktop · 台式机 3s + 外圈 CoW 保护)"
	default:
		return "0 (Auto · 智能电池/UPS 三级自适应)"
	}
}

func formatVolPhaseFlags(flags uint32) string {
	var tags []string
	if (flags & ioctl.VolFlagCachingActive) != 0 {
		tags = append(tags, "ACTIVE")
	}
	if (flags & ioctl.VolFlagCowLogAttached) != 0 {
		tags = append(tags, "SEQ-COW")
	}
	if (flags & ioctl.VolFlagCowPinned) != 0 {
		tags = append(tags, "PINNED")
	}
	if (flags & ioctl.VolFlagEarlyCowReplayed) != 0 {
		tags = append(tags, "PHASE0-COW-REPLAYED")
	}
	if (flags & ioctl.VolFlagEarlyHotPackLoaded) != 0 {
		tags = append(tags, "PHASE0-HOTPACK")
	}
	if (flags & ioctl.VolFlagPowerBatteryOK) != 0 {
		tags = append(tags, "PWR-BAT-15S")
	} else if (flags & ioctl.VolFlagPowerSafeDesktop) != 0 {
		tags = append(tags, "PWR-DESK-3S")
	} else if (flags & ioctl.VolFlagPowerLowBatteryWT) != 0 {
		tags = append(tags, "PWR-LOWBAT-0MS")
	}
	if len(tags) == 0 {
		return fmt.Sprintf("0x%X", flags)
	}
	return strings.Join(tags, "|")
}

func (a *guiApp) postLog(format string, args ...any) {
	line := fmt.Sprintf("[%s] %s", time.Now().Format("15:04:05"), fmt.Sprintf(format, args...))
	a.logMu.Lock()
	a.logQueue = append(a.logQueue, line)
	if a.logFile != nil {
		_, _ = fmt.Fprintln(a.logFile, line)
		_ = a.logFile.Sync()
	}
	a.logMu.Unlock()
	if a.hwndMain != 0 {
		procPostMessageW.Call(uintptr(a.hwndMain), wmAppLog, 0, 0)
	}
}

func (a *guiApp) flushLogsToEdit() {
	a.logMu.Lock()
	if len(a.logQueue) == 0 {
		a.logMu.Unlock()
		return
	}
	batch := strings.Join(a.logQueue, "\r\n") + "\r\n"
	a.logQueue = a.logQueue[:0]
	a.logMu.Unlock()

	if a.hwndEdtLog == 0 {
		return
	}
	n, _, _ := procGetWindowTextLengthW.Call(uintptr(a.hwndEdtLog))
	procSendMessageW.Call(uintptr(a.hwndEdtLog), emSetSel, n, n)
	procSendMessageW.Call(uintptr(a.hwndEdtLog), emReplaceSel, 0, uintptr(unsafe.Pointer(u16Ptr(batch))))
	procSendMessageW.Call(uintptr(a.hwndEdtLog), emScrollCaret, 0, 0)
}

func (a *guiApp) queryLiveDriverSummary() string {
	if a.inWinPE {
		return "STATE // WinPE 离线系统维护模式已激活 — 请在下方选择目标 Windows 分区执行免进系统离线注入"
	}
	client, err := ioctl.Open()
	if err == nil {
		defer client.Close()
		gs, gerr := client.GetGlobalStatus()
		vols, _ := client.ListVolumes()
		if gerr == nil {
			activeCnt := 0
			for _, v := range vols {
				if (v.Flags & ioctl.VolFlagCachingActive) != 0 {
					activeCnt++
				}
			}
			return fmt.Sprintf(
				"STATE // anertia.sys v%d.%d.%d 在线运行中  ·  加速分区: %d/%d  ·  L1 弹性缓存: %.0f / %.0f MiB  ·  脏块: %.2f MiB",
				gs.VersionMajor, gs.VersionMinor, gs.VersionPatch,
				activeCnt, len(vols),
				float64(gs.TotalCacheUsedBytes)/(1024*1024),
				float64(gs.TotalCacheBudgetBytes)/(1024*1024),
				float64(gs.TotalDirtyBytes)/(1024*1024),
			)
		}
	}

	if startVal, ok := regReadDwordKey(`SYSTEM\CurrentControlSet\Services\`+peinject.DriverService, "Start"); ok && startVal == 0 {
		return "STATE // Anertia Boot-Start 卷过滤驱动已注册 — 重启系统即可进入 Phase-0 无惯性态加速"
	}
	return "STATE // 当前系统尚未部署 Anertia 内核引擎 — 点击下方「一键部署至当前系统」即刻安装"
}

func (a *guiApp) refreshLiveStatusBanner() {
	setWindowText(a.hwndLblLiveStat, a.queryLiveDriverSummary())
}

func (a *guiApp) populateTargetDrives(preservePath string) {
	if a.hwndCmbTarget == 0 {
		return
	}
	procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbResetContent, 0, 0)
	targets := peinject.AutoDetectWindowsTargets()
	selectedIdx := -1

	for i, drv := range targets {
		info := InspectOfflineTarget(drv, a.installerMachine)
		item := drv
		if info.HasNtoskrnl {
			tag := FormatPEMachine(info.TargetMachine)
			if info.ArchMismatch {
				tag += " · 架构冲突!"
			}
			item = fmt.Sprintf("%s  [Windows %s]", drv, tag)
		}
		procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbAddString, 0, uintptr(unsafe.Pointer(u16Ptr(item))))
		if preservePath != "" && strings.EqualFold(ExtractTargetPath(preservePath), drv) {
			selectedIdx = i
		}
	}

	if preservePath != "" {
		if selectedIdx >= 0 {
			procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbSetCurSel, uintptr(selectedIdx), 0)
		} else {
			setWindowText(a.hwndCmbTarget, preservePath)
		}
	} else if len(targets) > 0 {
		pick := 0
		sysDrive := strings.ToUpper(filepath.VolumeName(os.Getenv("SystemRoot")))
		for i, drv := range targets {
			if !a.inWinPE && !strings.EqualFold(drv, sysDrive) {
				pick = i
				break
			}
		}
		procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbSetCurSel, uintptr(pick), 0)
	}
	a.updateOfflineArchLabel()
}

func (a *guiApp) currentTargetComboText() string {
	return getWindowText(a.hwndCmbTarget)
}

func (a *guiApp) updateOfflineArchLabelOnSelChange() {
	idx, _, _ := procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbGetCurSel, 0, 0)
	if int32(idx) >= 0 {
		tlen, _, _ := procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbGetLBTextLen, idx, 0)
		if int(tlen) > 0 {
			buf := make([]uint16, int(tlen)+2)
			procSendMessageW.Call(uintptr(a.hwndCmbTarget), cbGetLBText, idx, uintptr(unsafe.Pointer(&buf[0])))
			txt := syscall.UTF16ToString(buf)
			info := InspectOfflineTarget(txt, a.installerMachine)
			a.hasArchMismatch = info.ArchMismatch || (!info.HasSystemHive && info.CleanRoot != "")
			setWindowText(a.hwndLblArch, "ARCH GUARD // "+info.StatusBadge())
			return
		}
	}
	a.updateOfflineArchLabel()
}

func (a *guiApp) updateOfflineArchLabel() {
	if !a.isOfflineMode {
		sysRoot := os.Getenv("SystemRoot")
		if sysRoot == "" {
			sysRoot = `C:\Windows`
		}
		vol := filepath.VolumeName(sysRoot)
		a.hasArchMismatch = false
		setWindowText(a.hwndLblArch, fmt.Sprintf("ARCH GUARD // 在线系统盘 %s (%s) · 内核架构 %s 匹配通过", vol, sysRoot, FormatPEMachine(a.installerMachine)))
		return
	}
	raw := a.currentTargetComboText()
	info := InspectOfflineTarget(raw, a.installerMachine)
	a.hasArchMismatch = info.ArchMismatch || (!info.HasSystemHive && info.CleanRoot != "")
	setWindowText(a.hwndLblArch, "ARCH GUARD // "+info.StatusBadge())
}

func (a *guiApp) applyModeUI(offline bool) {
	if a.inWinPE {
		offline = true
	}
	a.isOfflineMode = offline
	setChecked(a.hwndRadLive, !offline)
	setChecked(a.hwndRadOffline, offline)
	enableCtrl(a.hwndRadLive, !a.inWinPE && !a.busy)
	enableCtrl(a.hwndRadOffline, !a.busy)

	enableCtrl(a.hwndCmbTarget, offline && !a.busy)
	enableCtrl(a.hwndBtnBrowse, offline && !a.busy)
	enableCtrl(a.hwndBtnScan, offline && !a.busy)

	if offline {
		setWindowText(a.hwndBtnInstall, "一键注入离线系统 (Offline Inject)")
		setWindowText(a.hwndBtnUninstall, "从离线镜像移除 (Offline Remove)")
	} else {
		setWindowText(a.hwndBtnInstall, "一键部署至当前系统 (Live Install)")
		setWindowText(a.hwndBtnUninstall, "从当前系统卸载 (Live Uninstall)")
	}
	a.updateOfflineArchLabel()
}

func (a *guiApp) setBusy(busy bool) {
	a.busy = busy
	a.applyModeUI(a.isOfflineMode)
	enableCtrl(a.hwndCmbPower, !busy)
	enableCtrl(a.hwndChkNonSys, !busy)
	enableCtrl(a.hwndChkForceAll, !busy)
	enableCtrl(a.hwndChkTestSign, !busy)
	enableCtrl(a.hwndBtnInstall, !busy)
	enableCtrl(a.hwndBtnUninstall, !busy)
	enableCtrl(a.hwndBtnStatus, !busy)
}

func (a *guiApp) browseOfflineFolder() {
	if procSHBrowseForFolderW.Find() != nil || procSHGetPathFromIDListW.Find() != nil {
		a.postLog("当前最小化 WinPE 环境未加载图形目录对话框，请直接在输入框键入目标路径 (如 D: 或 C:\\MountedWIM)")
		return
	}
	if procCoInitializeEx.Find() == nil {
		procCoInitializeEx.Call(0, 2) // COINIT_APARTMENTTHREADED
	}
	dispBuf := make([]uint16, 260)
	var bi browseInfoW
	bi.hwndOwner = a.hwndMain
	bi.pszDisplayName = &dispBuf[0]
	bi.lpszTitle = u16Ptr("选择离线 Windows 分区根目录 (如 D:\\) 或包含 Windows\\System32\\config 的镜像目录:")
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
		chosen := syscall.UTF16ToString(pathBuf)
		setWindowText(a.hwndCmbTarget, chosen)
		a.updateOfflineArchLabel()
		a.postLog("已定位离线目标路径: %s", chosen)
	}
}

func (a *guiApp) selectedPowerMode() uint32 {
	idx, _, _ := procSendMessageW.Call(uintptr(a.hwndCmbPower), cbGetCurSel, 0, 0)
	switch int32(idx) {
	case 1:
		return PowerModeAggressive
	case 2:
		return PowerModeSafeDesktop
	default:
		return PowerModeAuto
	}
}

func (a *guiApp) showPopup(title, body string, flags uint32) {
	if a.cli.AutoInstall || a.cli.AutoUninstall {
		return
	}
	procMessageBoxW.Call(
		uintptr(a.hwndMain),
		uintptr(unsafe.Pointer(u16Ptr(body))),
		uintptr(unsafe.Pointer(u16Ptr(title))),
		uintptr(flags),
	)
}

func (a *guiApp) startInstallOrInject() {
	if a.busy {
		return
	}
	isOffline := a.isOfflineMode
	rawTarget := a.currentTargetComboText()
	powerMode := a.selectedPowerMode()
	cacheNonSys := isChecked(a.hwndChkNonSys)
	forceAll := isChecked(a.hwndChkForceAll)
	enableTestSign := isChecked(a.hwndChkTestSign)

	var targetInfo OfflineTargetInfo
	if isOffline {
		targetInfo = InspectOfflineTarget(rawTarget, a.installerMachine)
		if err := targetInfo.ValidateForInject(); err != nil {
			a.postLog("[ERROR] %v", err)
			a.showPopup("Anertia 离线目标校验未通过", err.Error(), mbOK|mbIconError)
			if a.cli.AutoInstall {
				a.exitCode = 1
				if a.cli.AutoCloseMs > 0 {
					procSetTimer.Call(uintptr(a.hwndMain), timerIDAutoClose, uintptr(a.cli.AutoCloseMs), 0)
				}
			}
			return
		}
	}

	a.setBusy(true)
	go func() {
		var opErr error
		defer func() {
			errFlag := uintptr(0)
			if opErr != nil {
				errFlag = 1
			}
			procPostMessageW.Call(uintptr(a.hwndMain), wmAppOpDone, errFlag, 0)
		}()

		a.postLog("────────────────────────────────────────────────────────────")
		a.postLog("正在解包并校验内嵌签名载荷 (%s // %s)...", peinject.DriverFileName, FormatPEMachine(a.installerMachine))
		pkgDir, embedded, cleanup, err := ResolveOrUnpackPayload(a.installerMachine)
		if err != nil {
			opErr = err
			a.postLog("[ERROR] 载荷校验失败: %v", err)
			return
		}
		defer cleanup()
		if embedded {
			a.postLog("已解包自包含签名驱动包至隔离沙箱: %s", pkgDir)
		} else {
			a.postLog("使用本地驱动目录: %s", pkgDir)
		}

		opts := peinject.InjectOptions{
			PackageDir:          pkgDir,
			SkipBCD:             !enableTestSign,
			DeferWriteMs:        15000,
			PowerPolicyMode:     powerMode,
			ForceAllDisks:       forceAll,
			CacheNonSystemDisks: cacheNonSys,
		}

		if !isOffline {
			a.postLog("执行【当前运行系统安装 (Live Windows 10/11)】...")
			a.postLog("参数: PowerPolicyMode=%s | ForceAllDisks=%v | CacheNonSystemDisks=%v | TestSigning=%v",
				powerModeLabel(powerMode), forceAll, cacheNonSys, enableTestSign)

			// Stop running companion service before updating binary to prevent sharing violation
			_, _ = runQuietCmd("sc.exe", "stop", peinject.UserService)
			time.Sleep(350 * time.Millisecond)

			rep, ierr := peinject.InstallLive(opts)
			if ierr != nil {
				opErr = ierr
				a.postLog("[ERROR] 当前系统安装失败: %v", ierr)
				return
			}

			a.postLog("系统卷: %s | ControlSet: %s | PowerPolicyMode=%d", rep.TargetRoot, rep.ControlSet, powerMode)
			a.postLog("Volume UpperFilters 栈: %s", strings.Join(rep.UpperFiltersNow, " -> "))
			if rep.CertThumbprint != "" {
				a.postLog("已写入测试签名根证书 (SHA1: %s) 至 ROOT & TrustedPublisher", rep.CertThumbprint)
			}
			if len(rep.BCDPathsPatched) > 0 {
				a.postLog("已激活 BCD TestSigning: %s", strings.Join(rep.BCDPathsPatched, ", "))
			}
			for _, w := range rep.Warnings {
				a.postLog("[WARN] %s", w)
			}
			a.postLog("[SUCCESS] ANERTIA v%s 已部署至当前系统！重启后即进入 Phase-0 无惯性态内核加速。", appVersion)
		} else {
			opts.TargetRoot = targetInfo.CleanRoot
			if !targetInfo.IsDriveRoot || targetInfo.IsHiveOnlyStaging {
				opts.SkipDism = true
				opts.SkipBCD = true
				a.postLog("目录型离线目标 (%s): 启用纯离线 SYSTEM/SOFTWARE 配置单元安全注入 (跳过 DISM 与宿主机 BCD)", targetInfo.CleanRoot)
			}
			a.postLog("执行【WinPE / 离线系统镜像注入】 -> 目标: %s", targetInfo.CleanRoot)
			a.postLog("参数: PowerPolicyMode=%s | ForceAllDisks=%v | CacheNonSystemDisks=%v | SkipBCD=%v",
				powerModeLabel(powerMode), forceAll, cacheNonSys, opts.SkipBCD)

			rep, ierr := peinject.InjectOffline(opts)
			if ierr != nil {
				opErr = ierr
				a.postLog("[ERROR] 离线系统注入失败: %v", ierr)
				return
			}

			a.postLog("离线目标: %s | ControlSet: %s | DISM 驱动库暂存: %v | PowerPolicyMode=%d",
				rep.TargetRoot, rep.ControlSet, rep.DismApplied, powerMode)
			a.postLog("离线 Volume UpperFilters 栈: %s", strings.Join(rep.UpperFiltersNow, " -> "))
			if rep.CertThumbprint != "" {
				a.postLog("已向离线 SOFTWARE 注册表注入测试根证书 (SHA1: %s)", rep.CertThumbprint)
			}
			if len(rep.BCDPathsPatched) > 0 {
				a.postLog("已修补离线 EFI/MBR BCD TestSigning: %s", strings.Join(rep.BCDPathsPatched, ", "))
			}
			for _, w := range rep.Warnings {
				a.postLog("[WARN] %s", w)
			}
			a.postLog("[SUCCESS] ANERTIA v%s 离线注入完成！目标 Windows 首次引导即在 Phase-0 接管卷加速。", appVersion)
		}
	}()
}

func (a *guiApp) startUninstallOrRemove() {
	if a.busy {
		return
	}
	isOffline := a.isOfflineMode
	rawTarget := a.currentTargetComboText()
	cleanTarget := ExtractTargetPath(rawTarget)

	if isOffline {
		info := InspectOfflineTarget(cleanTarget, a.installerMachine)
		if !info.HasSystemHive {
			msg := fmt.Sprintf("目标路径 %s 未找到 Windows\\System32\\config\\SYSTEM 离线注册表", cleanTarget)
			a.postLog("[ERROR] %s", msg)
			a.showPopup("Anertia 离线移除校验失败", msg, mbOK|mbIconError)
			if a.cli.AutoUninstall {
				a.exitCode = 1
				if a.cli.AutoCloseMs > 0 {
					procSetTimer.Call(uintptr(a.hwndMain), timerIDAutoClose, uintptr(a.cli.AutoCloseMs), 0)
				}
			}
			return
		}
	}

	if !a.cli.AutoUninstall {
		prompt := "确定要从当前 Windows 系统中卸载 Anertia 内核引擎与伴随服务吗？（卸载前自动刷写全部脏数据，重启完成内核脱钩）"
		if isOffline {
			prompt = fmt.Sprintf("确定要从离线目标系统 [%s] 中移除 Anertia 驱动与 UpperFilters 注册表项吗？", cleanTarget)
		}
		ret, _, _ := procMessageBoxW.Call(
			uintptr(a.hwndMain),
			uintptr(unsafe.Pointer(u16Ptr(prompt))),
			uintptr(unsafe.Pointer(u16Ptr("确认卸载 / 移除 Anertia"))),
			mbYesNo|mbIconWarning,
		)
		if ret != idYes {
			return
		}
	}

	a.setBusy(true)
	go func() {
		var opErr error
		defer func() {
			errFlag := uintptr(0)
			if opErr != nil {
				errFlag = 1
			}
			procPostMessageW.Call(uintptr(a.hwndMain), wmAppOpDone, errFlag, 0)
		}()

		a.postLog("────────────────────────────────────────────────────────────")
		if !isOffline {
			a.postLog("开始从【当前运行系统】安全卸载 Anertia...")
			if cli, oerr := ioctl.Open(); oerr == nil {
				if vols, lerr := cli.ListVolumes(); lerr == nil {
					for _, v := range vols {
						if (v.Flags & ioctl.VolFlagCachingActive) != 0 {
							a.postLog("正在刷写卷 #%d 缓存脏块并回写外圈 CoW 日志...", v.VolumeID)
							_ = cli.FlushVolume(v.VolumeID, true)
						}
					}
				}
				_ = cli.Close()
			}

			rep, uerr := peinject.UninstallLive(a.cli.DisableTestSigning)
			if uerr != nil {
				opErr = uerr
				a.postLog("[ERROR] 当前系统卸载失败: %v", uerr)
				return
			}
			a.postLog("已清理服务注册项，当前 Volume UpperFilters: %s", strings.Join(rep.UpperFiltersNow, " -> "))
			a.postLog("[SUCCESS] Anertia 已从当前系统安全卸载！重启 Windows 后完成内核卸载。")
		} else {
			a.postLog("开始从离线目标 [%s] 移除 Anertia...", cleanTarget)
			uopts := peinject.InjectOptions{
				TargetRoot:      cleanTarget,
				DisableTestSign: a.cli.DisableTestSigning && IsDriveRootPath(cleanTarget),
			}
			rep, uerr := peinject.UninjectOffline(uopts)
			if uerr != nil {
				opErr = uerr
				a.postLog("[ERROR] 离线移除失败: %v", uerr)
				return
			}
			a.postLog("离线目标 %s (%s) UpperFilters 已恢复为: %s", rep.TargetRoot, rep.ControlSet, strings.Join(rep.UpperFiltersNow, " -> "))
			a.postLog("[SUCCESS] 已从离线系统 [%s] 完整移除 Anertia！", cleanTarget)
		}
	}()
}

func (a *guiApp) logDiagnostics() {
	a.postLog("────────────────────────────────────────────────────────────")
	a.postLog("TELEMETRY // WinPE=%v | Admin=%v | TargetArch=%s | Embedded=%v (%.1f KiB)",
		a.inWinPE, a.isAdmin, FormatPEMachine(a.installerMachine), a.hasEmbedded, float64(a.embeddedSysBytes)/1024.0)
	a.refreshLiveStatusBanner()
	a.postLog("%s", a.queryLiveDriverSummary())
	if !a.inWinPE {
		if client, err := ioctl.Open(); err == nil {
			defer client.Close()
			if vols, lerr := client.ListVolumes(); lerr == nil {
				for _, v := range vols {
					a.postLog("  VOL#%d [Disk %d Part %d] L1=%.1f MiB | Dirty=%.2f MiB | Hits=%d | Absorbed=%d | Defer=%dms | %s",
						v.VolumeID, v.DiskNumber, v.PartitionNumber,
						float64(v.CacheUsedBytes)/(1024*1024),
						float64(v.DirtyBytes)/(1024*1024),
						v.ReadHits, v.WriteAbsorbed, v.DeferWriteMs,
						formatVolPhaseFlags(v.Flags))
				}
			}
		}
	}
}

// paintSwissChrome renders the Avant-Garde Swiss Minimalist Light UI:
// Obsidian architectural header + International Orange/Cobalt split rule & badge +
// crisp #FFFFFF white structural cards on #F4F4F0 gallery paper + Obsidian telemetry terminal header.
func (a *guiApp) paintSwissChrome(hwnd syscall.Handle) {
	var ps paintStruct
	hdc, _, _ := procBeginPaint.Call(uintptr(hwnd), uintptr(unsafe.Pointer(&ps)))
	if hdc == 0 {
		return
	}
	defer procEndPaint.Call(uintptr(hwnd), uintptr(unsafe.Pointer(&ps)))

	var rc winRect
	procGetClientRect.Call(uintptr(hwnd), uintptr(unsafe.Pointer(&rc)))

	// 0. Swiss Obsidian Top Header (0..82)
	hdrH := a.scale(82)
	hdrRect := winRect{Left: 0, Top: 0, Right: rc.Right, Bottom: hdrH}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&hdrRect)), uintptr(a.brObsidian))

	// Left 6px International Orange structural pillar
	pillarRect := winRect{Left: 0, Top: 0, Right: a.scale(6), Bottom: hdrH}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&pillarRect)), uintptr(a.brOrange))

	// Bottom 3px split architectural rule (Orange 0..260, Cobalt 260..Right)
	splitX := a.scale(260)
	ruleOrange := winRect{Left: 0, Top: hdrH, Right: splitX, Bottom: hdrH + a.scale(3)}
	ruleCobalt := winRect{Left: splitX, Top: hdrH, Right: rc.Right, Bottom: hdrH + a.scale(3)}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&ruleOrange)), uintptr(a.brOrange))
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&ruleCobalt)), uintptr(a.brCobalt))

	procSetBkMode.Call(hdc, transparentBk)

	// Top-right Architecture Pill Badge (#FF4F00 solid pill)
	archShort := "X64"
	if a.installerMachine == PEMachineARM64 {
		archShort = "ARM64"
	}
	badgeRect := winRect{
		Left:   rc.Right - a.scale(158),
		Top:    a.scale(16),
		Right:  rc.Right - a.scale(20),
		Bottom: a.scale(42),
	}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&badgeRect)), uintptr(a.brOrange))
	procSelectObject.Call(hdc, uintptr(a.fontBadge))
	procSetTextColor.Call(hdc, uintptr(rgb(255, 255, 255)))
	badgeTxt := fmt.Sprintf("%s // PE32+", archShort)
	procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(u16Ptr(badgeTxt))), ^uintptr(0), uintptr(unsafe.Pointer(&badgeRect)), dtCenter|dtVCenter|dtSingleLine|dtNoPrefix)

	// Header Wordmark
	wordmark := fmt.Sprintf("ANERTIA  //  ZERO-INERTIA KERNEL ENGINE  v%s", appVersion)
	wmRect := winRect{Left: a.scale(22), Top: a.scale(14), Right: badgeRect.Left - a.scale(12), Bottom: a.scale(44)}
	procSelectObject.Call(hdc, uintptr(a.fontWordmark))
	procSetTextColor.Call(hdc, uintptr(rgb(250, 250, 250)))
	procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(u16Ptr(wordmark))), ^uintptr(0), uintptr(unsafe.Pointer(&wmRect)), dtLeft|dtSingleLine|dtNoPrefix)

	// Header Sub-caption
	envTag := "LIVE WINDOWS 10/11"
	if a.inWinPE {
		envTag = "WINPE OFFLINE ENVIRONMENT"
	}
	admTag := "ADMIN READY"
	if !a.isAdmin {
		admTag = "ELEVATION REQUIRED"
	}
	subCaption := fmt.Sprintf("无惯性态存储相变引擎  ·  %s  ·  %s  ·  Phase-0 CoW Replay + HotPack T2 + UPS Tiering", envTag, admTag)
	subRect := winRect{Left: a.scale(22), Top: a.scale(48), Right: rc.Right - a.scale(20), Bottom: hdrH - a.scale(6)}
	procSelectObject.Call(hdc, uintptr(a.fontSub))
	procSetTextColor.Call(hdc, uintptr(rgb(161, 161, 170)))
	procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(u16Ptr(subRectText(subCaption)))), ^uintptr(0), uintptr(unsafe.Pointer(&subRect)), dtLeft|dtSingleLine|dtNoPrefix)

	// 1. White Architectural Card 01 — Deployment Topology (y: 96..198)
	card1 := winRect{Left: a.scale(16), Top: a.scale(96), Right: rc.Right - a.scale(16), Bottom: a.scale(198)}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&card1)), uintptr(a.brCard))
	procFrameRect.Call(hdc, uintptr(unsafe.Pointer(&card1)), uintptr(a.brCardBorder))
	card1Stripe := winRect{Left: card1.Left, Top: card1.Top, Right: card1.Left + a.scale(4), Bottom: card1.Bottom}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&card1Stripe)), uintptr(a.brCobalt))

	sec1Hdr := winRect{Left: a.scale(30), Top: a.scale(104), Right: card1.Right - a.scale(16), Bottom: a.scale(122)}
	procSelectObject.Call(hdc, uintptr(a.fontSection))
	procSetTextColor.Call(hdc, uintptr(rgb(255, 79, 0)))
	procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(u16Ptr("01 // DEPLOYMENT TOPOLOGY  ·  部署拓扑模式"))), ^uintptr(0), uintptr(unsafe.Pointer(&sec1Hdr)), dtLeft|dtSingleLine|dtNoPrefix)

	// 2. White Architectural Card 02 — Target Volume & Phase Policy (y: 208..414)
	card2 := winRect{Left: a.scale(16), Top: a.scale(208), Right: rc.Right - a.scale(16), Bottom: a.scale(414)}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&card2)), uintptr(a.brCard))
	procFrameRect.Call(hdc, uintptr(unsafe.Pointer(&card2)), uintptr(a.brCardBorder))
	card2Stripe := winRect{Left: card2.Left, Top: card2.Top, Right: card2.Left + a.scale(4), Bottom: card2.Bottom}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&card2Stripe)), uintptr(a.brOrange))

	sec2Hdr := winRect{Left: a.scale(30), Top: a.scale(216), Right: card2.Right - a.scale(16), Bottom: a.scale(234)}
	procSelectObject.Call(hdc, uintptr(a.fontSection))
	procSetTextColor.Call(hdc, uintptr(rgb(255, 79, 0)))
	procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(u16Ptr("02 // TARGET VOLUME & PHASE-TRANSITION POLICY  ·  目标卷与断电保护策略"))), ^uintptr(0), uintptr(unsafe.Pointer(&sec2Hdr)), dtLeft|dtSingleLine|dtNoPrefix)

	// 3. Obsidian Telemetry Stream Card Header (y: 468..642)
	termCard := winRect{Left: a.scale(16), Top: a.scale(468), Right: rc.Right - a.scale(16), Bottom: a.scale(642)}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&termCard)), uintptr(a.brObsidian))
	termHdr := winRect{Left: termCard.Left, Top: termCard.Top, Right: termCard.Right, Bottom: a.scale(492)}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&termHdr)), uintptr(a.brTermHdr))
	procFrameRect.Call(hdc, uintptr(unsafe.Pointer(&termCard)), uintptr(a.brTermBorder))
	termStripe := winRect{Left: termCard.Left, Top: termCard.Top, Right: termCard.Left + a.scale(4), Bottom: termHdr.Bottom}
	procFillRect.Call(hdc, uintptr(unsafe.Pointer(&termStripe)), uintptr(a.brOrange))

	sec3Hdr := winRect{Left: a.scale(28), Top: a.scale(472), Right: termCard.Right - a.scale(16), Bottom: a.scale(490)}
	procSelectObject.Call(hdc, uintptr(a.fontSection))
	procSetTextColor.Call(hdc, uintptr(rgb(244, 244, 245)))
	procDrawTextW.Call(hdc, uintptr(unsafe.Pointer(u16Ptr("03 // KERNEL TELEMETRY & EXECUTION STREAM  ·  实时内核部署与遥测流"))), ^uintptr(0), uintptr(unsafe.Pointer(&sec3Hdr)), dtLeft|dtSingleLine|dtNoPrefix)
}

func subRectText(s string) string {
	return s
}

func (a *guiApp) isWhiteCardControl(ctrl syscall.Handle) bool {
	switch ctrl {
	case a.hwndRadLive, a.hwndRadOffline, a.hwndLblLiveStat,
		a.hwndLblTargetCap, a.hwndLblPowerCap, a.hwndLblArch,
		a.hwndChkNonSys, a.hwndChkForceAll, a.hwndChkTestSign:
		return true
	default:
		return false
	}
}

func (a *guiApp) createControls(hwnd syscall.Handle) {
	mk := func(exStyle uint32, cls, text string, style uint32, x, y, w, h int32, id uintptr) syscall.Handle {
		c, _, _ := procCreateWindowExW.Call(
			uintptr(exStyle),
			uintptr(unsafe.Pointer(u16Ptr(cls))),
			uintptr(unsafe.Pointer(u16Ptr(text))),
			uintptr(style|wsChild|wsVisible),
			uintptr(a.scale(x)),
			uintptr(a.scale(y)),
			uintptr(a.scale(w)),
			uintptr(a.scale(h)),
			uintptr(hwnd),
			id,
			uintptr(a.hInst),
			0,
		)
		ch := syscall.Handle(c)
		setCtrlFont(ch, a.fontUI)
		return ch
	}

	// Card 01 controls (on pure #FFFFFF card y: 96..198)
	a.hwndRadLive = mk(0, "BUTTON", "当前运行系统安装 / 管理  (Live Windows 10/11 — 部署 Boot-Start 卷过滤驱动与 AnertiaSvc 服务)", bsRadioButton|wsTabStop, 32, 126, 718, 22, idRadLive)
	a.hwndRadOffline = mk(0, "BUTTON", "WinPE 离线系统镜像注入 / 移除  (Offline WIM / WinPE — 装机释放镜像后免进系统直接注入)", bsRadioButton|wsTabStop, 32, 150, 718, 22, idRadOffline)
	a.hwndLblLiveStat = mk(0, "STATIC", "", ssLeft, 34, 175, 716, 18, idLblLiveStat)
	setCtrlFont(a.hwndLblLiveStat, a.fontSub)

	// Card 02 controls (on pure #FFFFFF card y: 208..414)
	a.hwndLblTargetCap = mk(0, "STATIC", "离线目标盘符 / 目录:", ssLeft, 32, 242, 134, 20, idLblTargetCap)
	a.hwndCmbTarget = mk(0, "COMBOBOX", "", cbsDropdown|cbsAutoHScroll|cbsHasStrings|wsVScroll|wsTabStop, 168, 238, 396, 220, idCmbTarget)
	a.hwndBtnBrowse = mk(0, "BUTTON", "浏览目录...", bsPushButton|wsTabStop, 572, 237, 92, 26, idBtnBrowse)
	a.hwndBtnScan = mk(0, "BUTTON", "重扫磁盘", bsPushButton|wsTabStop, 670, 237, 82, 26, idBtnScan)

	a.hwndLblArch = mk(0, "STATIC", "", ssLeft, 168, 268, 584, 18, idLblArch)
	setCtrlFont(a.hwndLblArch, a.fontSub)

	a.hwndLblPowerCap = mk(0, "STATIC", "断电保护与电源策略:", ssLeft, 32, 296, 134, 20, idLblPowerCap)
	a.hwndCmbPower = mk(0, "COMBOBOX", "", cbsDropdownList|cbsHasStrings|wsVScroll|wsTabStop, 168, 292, 584, 160, idCmbPower)
	powerItems := []string{
		"智能自适应 [推荐]  (Auto: 电池/UPS 15s 聚合  ·  无电池台式机 3s + CoW  ·  低电量 <25% 紧急刷盘直写)",
		"激进相变性能模式  (Aggressive: 强制 15s 延迟写入合并与高频 NTFS 元数据消融)",
		"台式机稳妥模式  (Safe Desktop: 3s 延迟写入 + 外圈顺序 CoW 日志抗断电保护)",
	}
	for _, item := range powerItems {
		procSendMessageW.Call(uintptr(a.hwndCmbPower), cbAddString, 0, uintptr(unsafe.Pointer(u16Ptr(item))))
	}
	initPowerIdx := uintptr(0)
	if a.cli.HasPowerMode && a.cli.PowerMode <= 2 {
		initPowerIdx = uintptr(a.cli.PowerMode)
	}
	procSendMessageW.Call(uintptr(a.hwndCmbPower), cbSetCurSel, initPowerIdx, 0)

	a.hwndChkNonSys = mk(0, "BUTTON", "同时加速非系统盘机械硬盘  (CacheNonSystemDisks — 自动识别并跳过 SSD / NVMe 固态盘)", bsAutoCheckBox|wsTabStop, 32, 326, 718, 22, idChkNonSys)
	a.hwndChkForceAll = mk(0, "BUTTON", "强制在所有磁盘/虚拟机磁盘上启用  (ForceEnableOnAllDisks — Parallels / VMware 环境测试勾选)", bsAutoCheckBox|wsTabStop, 32, 352, 718, 22, idChkForceAll)
	a.hwndChkTestSign = mk(0, "BUTTON", "自动信任测试签名根证书并启用 BCD TestSigning  (测试签名驱动必选，需关闭 UEFI Secure Boot)", bsAutoCheckBox|wsTabStop, 32, 378, 718, 22, idChkTestSign)

	setChecked(a.hwndChkNonSys, a.cli.CacheNonSystem)
	setChecked(a.hwndChkForceAll, a.cli.ForceAllDisks)
	setChecked(a.hwndChkTestSign, !a.cli.SkipBCD)

	// Command Action Bar (y: 422..458)
	a.hwndBtnInstall = mk(0, "BUTTON", "一键部署至当前系统 (Live Install)", bsDefPushBtn|wsTabStop, 16, 422, 266, 36, idBtnInstall)
	setCtrlFont(a.hwndBtnInstall, a.fontBold)

	a.hwndBtnUninstall = mk(0, "BUTTON", "从当前系统卸载 (Live Uninstall)", bsPushButton|wsTabStop, 292, 422, 232, 36, idBtnUninstall)
	a.hwndBtnStatus = mk(0, "BUTTON", "刷新内核遥测", bsPushButton|wsTabStop, 534, 422, 124, 36, idBtnStatus)
	a.hwndBtnExit = mk(0, "BUTTON", "退出", bsPushButton|wsTabStop, 668, 422, 96, 36, idBtnExit)

	// Card 03 — Seamless Obsidian Telemetry Console (y: 493..640 inside 468..642 card)
	a.hwndEdtLog = mk(0, "EDIT", "", esMultiline|esAutoVScroll|esReadOnly|wsVScroll|wsTabStop, 22, 494, 744, 144, idEdtLog)
	setCtrlFont(a.hwndEdtLog, a.fontMono)
	procSendMessageW.Call(uintptr(a.hwndEdtLog), emSetLimitText, 512*1024, 0)

	// Initial mode & target population
	defaultOffline := a.inWinPE
	if a.cli.Mode == "offline" {
		defaultOffline = true
	} else if a.cli.Mode == "live" && !a.inWinPE {
		defaultOffline = false
	}
	a.refreshLiveStatusBanner()
	a.populateTargetDrives(a.cli.Target)
	a.applyModeUI(defaultOffline)

	a.postLog("ANERTIA // ZERO-INERTIA KERNEL ENGINE v%s (%s) 已就绪", appVersion, FormatPEMachine(a.installerMachine))
	if !a.isAdmin {
		a.postLog("[WARN] 当前进程未获得管理员权限！请右键「以管理员身份运行」再执行部署或离线注入。")
	}
	a.logDiagnostics()

	if a.cli.AutoInstall || a.cli.AutoUninstall {
		procSetTimer.Call(uintptr(hwnd), timerIDAutoTrigger, 250, 0)
	}
}

func wndProc(hwnd syscall.Handle, msg uint32, wParam, lParam uintptr) uintptr {
	switch msg {
	case wmCreate:
		app.hwndMain = hwnd
		app.createControls(hwnd)
		return 0

	case wmPaint:
		app.paintSwissChrome(hwnd)
		return 0

	case wmCtlColorStatic, wmCtlColorEdit:
		hdc := syscall.Handle(wParam)
		ctrl := syscall.Handle(lParam)
		if ctrl == app.hwndEdtLog {
			procSetTextColor.Call(uintptr(hdc), uintptr(rgb(228, 228, 231)))
			procSetBkColor.Call(uintptr(hdc), uintptr(rgb(10, 10, 12)))
			return uintptr(app.brObsidian)
		}
		if ctrl == app.hwndLblLiveStat {
			procSetTextColor.Call(uintptr(hdc), uintptr(rgb(29, 78, 216))) // Cobalt telemetry readout
			procSetBkColor.Call(uintptr(hdc), uintptr(rgb(255, 255, 255)))
			return uintptr(app.brCard)
		}
		if ctrl == app.hwndLblArch {
			if app.hasArchMismatch {
				procSetTextColor.Call(uintptr(hdc), uintptr(rgb(220, 38, 38))) // Crimson mismatch alert
			} else {
				procSetTextColor.Call(uintptr(hdc), uintptr(rgb(4, 120, 87))) // Swiss emerald verified
			}
			procSetBkColor.Call(uintptr(hdc), uintptr(rgb(255, 255, 255)))
			return uintptr(app.brCard)
		}
		if app.isWhiteCardControl(ctrl) {
			procSetTextColor.Call(uintptr(hdc), uintptr(rgb(15, 23, 42)))
			procSetBkColor.Call(uintptr(hdc), uintptr(rgb(255, 255, 255)))
			return uintptr(app.brCard)
		}
		procSetTextColor.Call(uintptr(hdc), uintptr(rgb(15, 23, 42)))
		procSetBkColor.Call(uintptr(hdc), uintptr(rgb(244, 244, 240)))
		return uintptr(app.brCanvas)

	case wmCommand:
		id := int(wParam & 0xFFFF)
		notif := int((wParam >> 16) & 0xFFFF)
		switch id {
		case idRadLive:
			app.applyModeUI(false)
			return 0
		case idRadOffline:
			app.applyModeUI(true)
			return 0
		case idCmbTarget:
			if notif == cbnSelChange {
				app.updateOfflineArchLabelOnSelChange()
			} else if notif == cbnEditChange {
				app.updateOfflineArchLabel()
			}
			return 0
		case idBtnBrowse:
			app.browseOfflineFolder()
			return 0
		case idBtnScan:
			cur := ExtractTargetPath(app.currentTargetComboText())
			app.populateTargetDrives(cur)
			app.postLog("已重新扫描 C:..Z: 离线 Windows 分区。")
			return 0
		case idBtnInstall:
			app.startInstallOrInject()
			return 0
		case idBtnUninstall:
			app.startUninstallOrRemove()
			return 0
		case idBtnStatus:
			app.logDiagnostics()
			return 0
		case idBtnExit:
			if !app.busy {
				procDestroyWindow.Call(uintptr(hwnd))
			}
			return 0
		}

	case wmTimer:
		switch wParam {
		case timerIDAutoTrigger:
			procKillTimer.Call(uintptr(hwnd), timerIDAutoTrigger)
			if app.cli.AutoInstall {
				app.startInstallOrInject()
			} else if app.cli.AutoUninstall {
				app.startUninstallOrRemove()
			}
			return 0
		case timerIDAutoClose:
			procKillTimer.Call(uintptr(hwnd), timerIDAutoClose)
			procDestroyWindow.Call(uintptr(hwnd))
			return 0
		}

	case wmAppLog:
		app.flushLogsToEdit()
		return 0

	case wmAppOpDone:
		app.flushLogsToEdit()
		app.setBusy(false)
		app.refreshLiveStatusBanner()
		if wParam != 0 {
			app.exitCode = 1
			app.showPopup("Anertia 操作未完成", "操作执行过程中出现错误，请查看下方内核遥测控制台详细信息。", mbOK|mbIconError)
		} else {
			app.showPopup("Anertia 操作成功", "操作已成功完成！详情请查看下方内核遥测控制台输出。", mbOK|mbIconInformation)
		}
		if (app.cli.AutoInstall || app.cli.AutoUninstall) && app.cli.AutoCloseMs > 0 {
			procSetTimer.Call(uintptr(hwnd), timerIDAutoClose, uintptr(app.cli.AutoCloseMs), 0)
		}
		return 0

	case wmClose:
		if app.busy {
			return 0
		}
		procDestroyWindow.Call(uintptr(hwnd))
		return 0

	case wmDestroy:
		procPostQuitMessage.Call(uintptr(app.exitCode))
		return 0
	}

	ret, _, _ := procDefWindowProcW.Call(uintptr(hwnd), uintptr(msg), wParam, lParam)
	return ret
}

func main() {
	// Win32 UI windows and message loops are strictly OS-thread-affine.
	runtime.LockOSThread()

	cliOpts, err := ParseCLIOptions(os.Args[1:])
	inPE := detectWinPE()
	admin := isProcessElevated(inPE)

	if !admin && !cliOpts.NoElevate {
		if tryRelaunchElevated(os.Args[1:]) {
			os.Exit(0)
		}
	}

	enablePerMonitorDPI()
	dpi := querySystemDPI()
	hMod, _, _ := procGetModuleHandleW.Call(0)
	hasEmb, embBytes := HasEmbeddedPayload()

	app = &guiApp{
		hInst:            syscall.Handle(hMod),
		dpi:              dpi,
		inWinPE:          inPE,
		isAdmin:          admin,
		installerMachine: InstallerArchMachine(),
		hasEmbedded:      hasEmb,
		embeddedSysBytes: embBytes,
		cli:              cliOpts,
	}

	if cliOpts.LogFile != "" {
		_ = os.MkdirAll(filepath.Dir(cliOpts.LogFile), 0o755)
		if lf, ferr := os.OpenFile(cliOpts.LogFile, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644); ferr == nil {
			app.logFile = lf
			defer lf.Close()
		}
	}
	if err != nil {
		app.postLog("[WARN] CLI 参数解析提示: %v", err)
	}

	// Swiss Minimalist Light palette brushes & ClearType DPI-scaled fonts
	mkBrush := func(c uint32) syscall.Handle {
		b, _, _ := procCreateSolidBrush.Call(uintptr(c))
		return syscall.Handle(b)
	}
	app.brCanvas = mkBrush(rgb(244, 244, 240))     // #F4F4F0 warm Swiss gallery canvas
	app.brCard = mkBrush(rgb(255, 255, 255))       // #FFFFFF crisp white cards
	app.brCardBorder = mkBrush(rgb(212, 212, 206)) // #D4D4CE architectural hairline
	app.brObsidian = mkBrush(rgb(10, 10, 12))      // #0A0A0C obsidian header & console
	app.brTermHdr = mkBrush(rgb(24, 24, 27))       // #18181B console micro-header
	app.brTermBorder = mkBrush(rgb(39, 39, 42))    // #27272A console border
	app.brOrange = mkBrush(rgb(255, 79, 0))        // #FF4F00 International Orange
	app.brCobalt = mkBrush(rgb(37, 99, 235))       // #2563EB Cobalt Blue

	app.fontWordmark = createUIFont("Microsoft YaHei UI", 13, 700, dpi)
	app.fontBadge = createUIFont("Microsoft YaHei UI", 8, 700, dpi)
	app.fontSection = createUIFont("Microsoft YaHei UI", 8, 700, dpi)
	app.fontBold = createUIFont("Microsoft YaHei UI", 9, 700, dpi)
	app.fontUI = createUIFont("Microsoft YaHei UI", 9, 400, dpi)
	app.fontSub = createUIFont("Microsoft YaHei UI", 8, 400, dpi)
	app.fontMono = createUIFont("Consolas", 9, 400, dpi)

	defer func() {
		for _, obj := range []syscall.Handle{
			app.fontWordmark, app.fontBadge, app.fontSection, app.fontBold, app.fontUI, app.fontSub, app.fontMono,
			app.brCanvas, app.brCard, app.brCardBorder, app.brObsidian, app.brTermHdr, app.brTermBorder, app.brOrange, app.brCobalt,
		} {
			if obj != 0 {
				procDeleteObject.Call(uintptr(obj))
			}
		}
	}()

	clsName := u16Ptr("AnertiaSetupWndClass")
	hCursor, _, _ := procLoadCursorW.Call(0, idcArrow)
	hIcon, _, _ := procLoadIconW.Call(0, idiShield)
	if hIcon == 0 {
		hIcon, _, _ = procLoadIconW.Call(0, idiApp)
	}

	var wc wndClassExW
	wc.cbSize = uint32(unsafe.Sizeof(wc))
	wc.style = 0x0003 // CS_HREDRAW | CS_VREDRAW
	wc.lpfnWndProc = syscall.NewCallback(wndProc)
	wc.hInstance = app.hInst
	wc.hIcon = syscall.Handle(hIcon)
	wc.hCursor = syscall.Handle(hCursor)
	wc.hbrBackground = app.brCanvas
	wc.lpszClassName = clsName
	wc.hIconSm = syscall.Handle(hIcon)

	if atom, _, regErr := procRegisterClassExW.Call(uintptr(unsafe.Pointer(&wc))); atom == 0 {
		fmt.Fprintf(os.Stderr, "RegisterClassExW failed: %v\n", regErr)
		os.Exit(1)
	}

	winStyle := uint32(wsOverlapped | wsCaption | wsSysMenu | wsMinimizeBox | wsClipChildren)
	rcWin := winRect{Left: 0, Top: 0, Right: app.scale(780), Bottom: app.scale(656)}
	procAdjustWindowRectEx.Call(uintptr(unsafe.Pointer(&rcWin)), uintptr(winStyle), 0, 0)
	winW := rcWin.Right - rcWin.Left
	winH := rcWin.Bottom - rcWin.Top

	var workArea winRect
	posX, posY := int32(100), int32(80)
	if ok, _, _ := procSystemParametersInfoW.Call(spiGetWorkArea, 0, uintptr(unsafe.Pointer(&workArea)), 0); ok != 0 {
		posX = workArea.Left + ((workArea.Right - workArea.Left - winW) / 2)
		posY = workArea.Top + ((workArea.Bottom - workArea.Top - winH) / 2)
		if posX < workArea.Left {
			posX = workArea.Left
		}
		if posY < workArea.Top {
			posY = workArea.Top
		}
	}

	winTitle := fmt.Sprintf("ANERTIA // ZERO-INERTIA KERNEL ENGINE v%s — Setup & WinPE Injector (%s)", appVersion, FormatPEMachine(app.installerMachine))
	hwnd, _, createErr := procCreateWindowExW.Call(
		0,
		uintptr(unsafe.Pointer(clsName)),
		uintptr(unsafe.Pointer(u16Ptr(winTitle))),
		uintptr(winStyle),
		uintptr(posX),
		uintptr(posY),
		uintptr(winW),
		uintptr(winH),
		0,
		0,
		uintptr(app.hInst),
		0,
	)
	if hwnd == 0 {
		fmt.Fprintf(os.Stderr, "CreateWindowExW failed: %v\n", createErr)
		os.Exit(1)
	}

	procShowWindow.Call(hwnd, swShow)
	procUpdateWindow.Call(hwnd)

	var m winMsg
	for {
		ret, _, _ := procGetMessageW.Call(uintptr(unsafe.Pointer(&m)), 0, 0, 0)
		if int32(ret) <= 0 {
			break
		}
		if isDlg, _, _ := procIsDialogMessageW.Call(hwnd, uintptr(unsafe.Pointer(&m))); isDlg == 0 {
			procTranslateMessage.Call(uintptr(unsafe.Pointer(&m)))
			procDispatchMessageW.Call(uintptr(unsafe.Pointer(&m)))
		}
	}

	os.Exit(app.exitCode)
}
