package main

import "strings"

const (
	LangEN   = "en"
	LangZhCN = "zh-CN"
	LangZhTW = "zh-TW"
	LangJA   = "ja"
	LangKO   = "ko"
)

// SupportedLangs defines the ordered language switcher entries.
var SupportedLangs = []struct {
	Code        string
	NativeLabel string
	ShortBadge  string
}{
	{LangEN, "English", "EN"},
	{LangZhCN, "简体中文", "简体中文"},
	{LangZhTW, "繁體中文", "繁體中文"},
	{LangJA, "日本語", "日本語"},
	{LangKO, "한국어", "한국어"},
}

// DetectLangFromWinLangID maps a Windows LANGID (from GetUserDefaultUILanguage)
// to one of the 5 supported UI languages.
func DetectLangFromWinLangID(langID uint16) string {
	primary := langID & 0x03FF
	sub := (langID >> 10) & 0x003F
	switch primary {
	case 0x04: // LANG_CHINESE
		switch sub {
		case 0x01, 0x03, 0x05: // TW, HK, MO
			return LangZhTW
		default: // CN, SG, fallback
			return LangZhCN
		}
	case 0x11: // LANG_JAPANESE
		return LangJA
	case 0x12: // LANG_KOREAN
		return LangKO
	default:
		return LangEN
	}
}

// NormalizeLangCode normalizes CLI/locale tags like "zh", "zh-hans", "ja-JP", "en-US".
func NormalizeLangCode(raw string) (string, bool) {
	s := strings.ToLower(strings.TrimSpace(strings.ReplaceAll(raw, "_", "-")))
	switch s {
	case "en", "en-us", "en-gb", "english":
		return LangEN, true
	case "zh", "zh-cn", "zh-sg", "zh-hans", "cn", "sc":
		return LangZhCN, true
	case "zh-tw", "zh-hk", "zh-mo", "zh-hant", "tw", "tc":
		return LangZhTW, true
	case "ja", "ja-jp", "jp", "japanese":
		return LangJA, true
	case "ko", "ko-kr", "kr", "korean":
		return LangKO, true
	default:
		return "", false
	}
}

// UIFontForLang returns the native ClearType Windows UI font for each locale.
func UIFontForLang(lang string) string {
	switch lang {
	case LangZhCN:
		return "Microsoft YaHei UI"
	case LangZhTW:
		return "Microsoft JhengHei UI"
	case LangJA:
		return "Yu Gothic UI"
	case LangKO:
		return "Malgun Gothic"
	default:
		return "Segoe UI"
	}
}

type uiStrings struct {
	langCode       string
	langButtonText string
	winTitle       string
	heroSubtitle   string

	// Card 1: Environment & Engine Status
	secStatus       string
	secOfflineInfo  string
	btnRefresh      string
	badgeAdmin      string
	badgeStdUser    string
	badgeWinPE      string
	lblOS           string
	lblArch         string
	osWinPE         string
	itemEngine      string
	itemCachePool   string
	itemPowerSafety string
	itemBootAccel   string

	// Status values (human-friendly, zero raw flags)
	stActiveFmt       string // "Active (v%d.%d.%d)"
	stRegistered      string
	stNotInstalled    string
	stStandby         string
	stDrivesFmt       string // "%d Drive(s) · %.1f / %.1f GB"
	stPwrSmartBat     string
	stPwrSafeDesk     string
	stPwrLowBat       string
	stPwrAuto         string
	stBootHotPack     string
	stBootJournal     string
	stBootRecovery    string
	stUnavailable     string
	stVersionMismatch string
	stPaused          string

	// Offline Card 1 fields
	itemTargetVol   string
	itemArchGuard   string
	itemSysRegistry string
	itemDeployType  string
	stArchMatched   string // "%s Matched"
	stArchMismatch  string // "Mismatch Blocked"
	stArchFolder    string
	stRegReady      string
	stRegMissing    string
	stModeDrive     string
	stModeFolder    string
	stNoneSelected  string

	// Card 2: Mode & Options
	secDeployment    string
	modeLiveTab      string
	modeOfflineTab   string
	lblTargetDrive   string
	btnBrowse        string
	btnRescan        string
	lblPowerProfile  string
	pwrAuto          string
	pwrPerf          string
	pwrSafe          string
	pwrDescAuto      string
	pwrDescPerf      string
	pwrDescSafe      string
	chkSecondaryHDD  string
	chkTestSigning   string
	chkForceAllDisks string

	// Action Bar
	btnInstall       string
	btnReinstall     string
	btnInjectOffline string
	btnUninstall     string
	btnRemoveOffline string
	btnDiagnose      string
	btnClose         string

	// Footer
	footerHint string

	// Dialogs & Logs (human-friendly)
	browseTitle         string
	confirmUninstall    string
	confirmRemoveFmt    string
	confirmTitle        string
	popupErrTitle       string
	popupDoneTitle      string
	popupErrBody        string
	popupDoneLive       string
	popupDoneOffline    string
	popupDoneUninstall  string
	popupDoneRemove     string
	logReadyLive        string
	logReadyWinPE       string
	logNeedAdmin        string
	logRescanDone       string
	logBrowseChosen     string
	logBrowseNoShell    string
	logUnpacking        string
	logUnpackErr        string
	logLiveInstalling   string
	logLiveDone         string
	logLiveFail         string
	logOfflineInjecting string
	logOfflineStaging   string
	logOfflineDone      string
	logOfflineFail      string
	logUninstalling     string
	logUninstallDone    string
	logUninstallFail    string
	logRemovingOffline  string
	logRemoveDone       string
	logRemoveFail       string
	logDiagSummary      string
	logDiagVolFmt       string
	logDiagNotRunning   string
	logDiagRecovery     string
	errMissingTarget    string
	errMissingHive      string
	errArchMismatchFmt  string
}

func getStrings(lang string) uiStrings {
	switch lang {
	case LangZhCN:
		return uiStrings{
			langCode:            LangZhCN,
			langButtonText:      "简体中文 ▾",
			winTitle:            "Anertia — 无惯性态硬盘加速安装器",
			heroSubtitle:        "消除机械硬盘寻道延迟 · 支持在线 Windows 10/11 与 WinPE 离线注入",
			secStatus:           "系统环境与加速状态",
			secOfflineInfo:      "离线目标系统校验",
			btnRefresh:          "刷新",
			badgeAdmin:          "管理员权限",
			badgeStdUser:        "标准用户 (自动提权)",
			badgeWinPE:          "WinPE 维护模式",
			lblOS:               "系统环境",
			lblArch:             "系统架构",
			osWinPE:             "Windows PE 离线维护环境",
			itemEngine:          "内核加速引擎",
			itemCachePool:       "弹性内存缓存",
			itemPowerSafety:     "断电保护策略",
			itemBootAccel:       "启动与日志",
			stActiveFmt:         "运行中 (v%d.%d.%d)",
			stRegistered:        "已注册，未运行",
			stNotInstalled:      "未安装",
			stStandby:           "待命",
			stDrivesFmt:         "%d 个分区 · %.1f / %.1f GB",
			stPwrSmartBat:       "电池/UPS 保护 (15秒)",
			stPwrSafeDesk:       "台式机安全模式 (3秒)",
			stPwrLowBat:         "低电量直写保护",
			stPwrAuto:           "智能自适应",
			stBootHotPack:       "已启动预热",
			stBootJournal:       "写入日志已挂接",
			stBootRecovery:      "启动恢复未完成",
			stUnavailable:       "无法读取状态",
			stVersionMismatch:   "驱动版本不匹配",
			stPaused:            "已暂停",
			itemTargetVol:       "目标系统位置",
			itemArchGuard:       "架构一致性校验",
			itemSysRegistry:     "离线系统配置",
			itemDeployType:      "注入方式",
			stArchMatched:       "%s 匹配通过",
			stArchMismatch:      "架构冲突已拦截",
			stArchFolder:        "离线注册表目录",
			stRegReady:          "已就绪",
			stRegMissing:        "未检测到",
			stModeDrive:         "WinPE 完整系统分区",
			stModeFolder:        "离线镜像目录",
			stNoneSelected:      "未选择",
			secDeployment:       "部署模式与加速设置",
			modeLiveTab:         "当前运行系统 (Live Windows)",
			modeOfflineTab:      "WinPE / 离线系统注入",
			lblTargetDrive:      "目标系统",
			btnBrowse:           "浏览...",
			btnRescan:           "重新扫描",
			lblPowerProfile:     "断电保护策略",
			pwrAuto:             "智能自适应",
			pwrPerf:             "性能优先",
			pwrSafe:             "台式机稳妥",
			pwrDescAuto:         "笔记本或 UPS 启用 15 秒聚合，台式机自动切换 3 秒防断电保护，低电量立即直写",
			pwrDescPerf:         "最大化吸收随机碎写（15 秒延迟合并），适合配备电池或 UPS 的设备",
			pwrDescSafe:         "缩短落盘周期至 3 秒并搭配外圈顺序日志，兼顾响应速度与断电安全",
			chkSecondaryHDD:     "同时加速其他机械硬盘分区（自动识别并跳过 SSD / NVMe）",
			chkTestSigning:      "安装社区测试证书并开启测试签名模式（需关闭 Secure Boot）",
			chkForceAllDisks:    "在固态硬盘与虚拟机磁盘上也强制启用（仅用于虚拟机测试）",
			btnInstall:          "一键安装",
			btnReinstall:        "重新安装",
			btnInjectOffline:    "一键注入离线系统",
			btnUninstall:        "卸载还原",
			btnRemoveOffline:    "从离线系统移除",
			btnDiagnose:         "状态诊断",
			btnClose:            "关闭",
			footerHint:          "无惯性态存储加速引擎 · 支持 Windows 10/11 在线部署与 WinPE 离线注入",
			browseTitle:         "选择离线 Windows 分区根目录（如 D:\\）或镜像目录：",
			confirmUninstall:    "确定要从当前系统卸载 Anertia 加速引擎吗？卸载前将自动保存全部缓存数据，重启后生效。",
			confirmRemoveFmt:    "确定要从离线目标「%s」移除 Anertia 驱动配置吗？",
			confirmTitle:        "确认操作",
			popupErrTitle:       "操作未完成",
			popupDoneTitle:      "操作已完成",
			popupErrBody:        "执行过程中遇到错误，请查看下方日志了解详情。",
			popupDoneLive:       "Anertia 已成功安装到当前系统，请重启电脑以开启加速。",
			popupDoneOffline:    "Anertia 已成功注入目标离线系统，首次开机将自动激活加速。",
			popupDoneUninstall:  "Anertia 已从当前系统卸载，重启电脑后完全生效。",
			popupDoneRemove:     "已从目标离线系统安全移除 Anertia。",
			logReadyLive:        "就绪。点击「一键安装」部署到当前系统，或切换至「WinPE / 离线系统注入」。",
			logReadyWinPE:       "已自动识别 WinPE 环境。请选择目标 Windows 分区并点击「一键注入离线系统」。",
			logNeedAdmin:        "提示：当前非管理员权限，执行安装或卸载时将自动请求管理员提权。",
			logRescanDone:       "已完成本地磁盘扫描，发现 %d 个离线 Windows 安装。",
			logBrowseChosen:     "已选择离线目标位置：%s",
			logBrowseNoShell:    "当前精简 WinPE 不支持目录浏览弹窗，请点击「重新扫描」选择目标分区。",
			logUnpacking:        "正在校验并准备内嵌签名驱动组件...",
			logUnpackErr:        "驱动组件校验失败：%v",
			logLiveInstalling:   "正在部署 Anertia 内核驱动与后台加速服务到当前系统...",
			logLiveDone:         "部署完成！驱动、伴随服务与证书已就绪，重启 Windows 后即刻生效。",
			logLiveFail:         "安装失败：%v",
			logOfflineInjecting: "正在向离线目标「%s」注入 Anertia 驱动与配置...",
			logOfflineStaging:   "检测到离线目录镜像，已跳过本机引导修改，仅更新目标离线系统配置。",
			logOfflineDone:      "离线注入完成！目标系统重启进入 Windows 后将自动开启加速。",
			logOfflineFail:      "离线注入失败：%v",
			logUninstalling:     "正在刷写缓存并从当前系统安全卸载 Anertia...",
			logUninstallDone:    "卸载完成！重启电脑后将恢复系统原始磁盘栈。",
			logUninstallFail:    "卸载失败：%v",
			logRemovingOffline:  "正在从离线目标「%s」移除 Anertia...",
			logRemoveDone:       "已从离线目标「%s」完整移除 Anertia。",
			logRemoveFail:       "离线移除失败：%v",
			logDiagSummary:      "状态检查完成：引擎 v%d.%d.%d 运行中，已加速 %d 个分区，内存缓存 %.0f / %.0f MB。",
			logDiagVolFmt:       "  · 磁盘 %d 分区 %d：缓存 %.0f MB | 命中 %d 次 | 吸收写入 %d 次 | 延迟 %d ms",
			logDiagNotRunning:   "当前系统尚未运行 Anertia 加速引擎。",
			logDiagRecovery:     "磁盘 %d 分区 %d 的启动恢复未完成。请保留原卷和写入日志，离线核查后再操作。",
			errMissingTarget:    "请先选择有效的离线 Windows 目标盘符或目录。",
			errMissingHive:      "目标位置「%s」中未找到 Windows 系统注册表文件。",
			errArchMismatchFmt:  "架构不匹配：目标系统为 %s，当前安装包为 %s，已自动阻止跨架构注入。",
		}

	case LangZhTW:
		return uiStrings{
			langCode:            LangZhTW,
			langButtonText:      "繁體中文 ▾",
			winTitle:            "Anertia — 無慣性態硬碟加速安裝程式",
			heroSubtitle:        "消除機械硬碟尋道延遲 · 支援線上 Windows 10/11 與 WinPE 離線注入",
			secStatus:           "系統環境與加速狀態",
			secOfflineInfo:      "離線目標系統校驗",
			btnRefresh:          "重新整理",
			badgeAdmin:          "系統管理員",
			badgeStdUser:        "標準使用者 (自動提權)",
			badgeWinPE:          "WinPE 維護模式",
			lblOS:               "系統環境",
			lblArch:             "系統架構",
			osWinPE:             "Windows PE 離線維護環境",
			itemEngine:          "核心加速引擎",
			itemCachePool:       "彈性記憶體快取",
			itemPowerSafety:     "斷電保護策略",
			itemBootAccel:       "啟動與日誌",
			stActiveFmt:         "運行中 (v%d.%d.%d)",
			stRegistered:        "已註冊，未執行",
			stNotInstalled:      "未安裝",
			stStandby:           "待命",
			stDrivesFmt:         "%d 個分割區 · %.1f / %.1f GB",
			stPwrSmartBat:       "電池/UPS 保護 (15秒)",
			stPwrSafeDesk:       "桌機安全模式 (3秒)",
			stPwrLowBat:         "低電量直寫保護",
			stPwrAuto:           "智慧自適應",
			stBootHotPack:       "已啟動預熱",
			stBootJournal:       "寫入日誌已掛載",
			stBootRecovery:      "啟動復原未完成",
			stUnavailable:       "無法讀取狀態",
			stVersionMismatch:   "驅動版本不符",
			stPaused:            "已暫停",
			itemTargetVol:       "目標系統位置",
			itemArchGuard:       "架構一致性校驗",
			itemSysRegistry:     "離線系統登錄檔",
			itemDeployType:      "注入方式",
			stArchMatched:       "%s 相符",
			stArchMismatch:      "架構衝突已攔截",
			stArchFolder:        "離線登錄檔目錄",
			stRegReady:          "已就緒",
			stRegMissing:        "未偵測到",
			stModeDrive:         "WinPE 完整系統磁碟區",
			stModeFolder:        "離線映像目錄",
			stNoneSelected:      "未選擇",
			secDeployment:       "部署模式與加速設定",
			modeLiveTab:         "目前運行系統 (Live Windows)",
			modeOfflineTab:      "WinPE / 離線系統注入",
			lblTargetDrive:      "目標系統",
			btnBrowse:           "瀏覽...",
			btnRescan:           "重新掃描",
			lblPowerProfile:     "斷電保護策略",
			pwrAuto:             "智慧自適應",
			pwrPerf:             "效能優先",
			pwrSafe:             "桌機穩妥",
			pwrDescAuto:         "筆電或 UPS 啟用 15 秒聚合，桌機自動切換 3 秒防斷電保護，低電量立即直寫",
			pwrDescPerf:         "最大化吸收隨機碎寫（15 秒延遲合併），適合配備電池或 UPS 的裝置",
			pwrDescSafe:         "縮短落碟週期至 3 秒並搭配外圈循序日誌，兼顧回應速度與斷電安全",
			chkSecondaryHDD:     "同時加速其他機械硬碟分割區（自動略過 SSD / NVMe）",
			chkTestSigning:      "安裝社群測試憑證並啟用測試簽章模式（需關閉 Secure Boot）",
			chkForceAllDisks:    "在固態硬碟與虛擬機磁碟上強制啟用（僅供虛擬機測試）",
			btnInstall:          "一鍵安裝",
			btnReinstall:        "重新安裝",
			btnInjectOffline:    "一鍵注入離線系統",
			btnUninstall:        "解除安裝",
			btnRemoveOffline:    "從離線系統移除",
			btnDiagnose:         "狀態診斷",
			btnClose:            "關閉",
			footerHint:          "無慣性態儲存加速引擎 · 支援 Windows 10/11 線上部署與 WinPE 離線注入",
			browseTitle:         "選擇離線 Windows 磁碟區根目錄（如 D:\\）或映像目錄：",
			confirmUninstall:    "確定要從目前系統解除安裝 Anertia 加速引擎嗎？解除前將自動寫回所有快取資料。",
			confirmRemoveFmt:    "確定要從離線目標「%s」移除 Anertia 驅動設定嗎？",
			confirmTitle:        "確認操作",
			popupErrTitle:       "操作未完成",
			popupDoneTitle:      "操作已完成",
			popupErrBody:        "執行過程中發生錯誤，請查看下方日誌了解詳情。",
			popupDoneLive:       "Anertia 已成功安裝至目前系統，請重新啟動電腦以開啟加速。",
			popupDoneOffline:    "Anertia 已成功注入目標離線系統，首次開機將自動啟用加速。",
			popupDoneUninstall:  "Anertia 已從目前系統解除安裝，重啟電腦後完全生效。",
			popupDoneRemove:     "已從目標離線系統安全移除 Anertia。",
			logReadyLive:        "就緒。點擊「一鍵安裝」部署至目前系統，或切換至「WinPE / 離線系統注入」。",
			logReadyWinPE:       "已自動偵測 WinPE 環境。請選擇目標 Windows 分割區並點擊「一鍵注入離線系統」。",
			logNeedAdmin:        "提示：目前非系統管理員權限，執行安裝或移除時將自動請求提權。",
			logRescanDone:       "已完成磁碟掃描，偵測到 %d 個離線 Windows 安裝。",
			logBrowseChosen:     "已選擇離線目標位置：%s",
			logBrowseNoShell:    "目前精簡 WinPE 不支援資料夾瀏覽視窗，請點擊「重新掃描」選擇磁碟區。",
			logUnpacking:        "正在驗證並準備內嵌簽章驅動元件...",
			logUnpackErr:        "驅動元件驗證失敗：%v",
			logLiveInstalling:   "正在部署 Anertia 核心驅動與背景加速服務至目前系統...",
			logLiveDone:         "部署完成！驅動、背景服務與憑證已就緒，重啟 Windows 後立即生效。",
			logLiveFail:         "安裝失敗：%v",
			logOfflineInjecting: "正在向離線目標「%s」注入 Anertia 驅動與設定...",
			logOfflineStaging:   "偵測到離線目錄映像，已略過本機開機修改，僅更新目標離線登錄檔。",
			logOfflineDone:      "離線注入完成！目標系統開機進入 Windows 後將自動啟用加速。",
			logOfflineFail:      "離線注入失敗：%v",
			logUninstalling:     "正在寫回快取並從目前系統安全移除 Anertia...",
			logUninstallDone:    "解除安裝完成！重啟電腦後將恢復原始磁碟堆疊。",
			logUninstallFail:    "解除安裝失敗：%v",
			logRemovingOffline:  "正在從離線目標「%s」移除 Anertia...",
			logRemoveDone:       "已從離線目標「%s」完整移除 Anertia。",
			logRemoveFail:       "離線移除失敗：%v",
			logDiagSummary:      "狀態檢查完成：引擎 v%d.%d.%d 運行中，已加速 %d 個分割區，記憶體快取 %.0f / %.0f MB。",
			logDiagVolFmt:       "  · 磁碟 %d 分割區 %d：快取 %.0f MB | 命中 %d 次 | 吸收寫入 %d 次 | 延遲 %d ms",
			logDiagNotRunning:   "目前系統尚未執行 Anertia 加速引擎。",
			logDiagRecovery:     "磁碟 %d 分割區 %d 的啟動復原未完成。請保留原磁碟區和寫入日誌，離線檢查後再操作。",
			errMissingTarget:    "請先選擇有效的離線 Windows 目標磁碟機代號或目錄。",
			errMissingHive:      "目標位置「%s」中找不到 Windows 系統登錄檔。",
			errArchMismatchFmt:  "架構不相符：目標系統為 %s，目前安裝程式為 %s，已自動阻擋跨架構注入。",
		}

	case LangJA:
		return uiStrings{
			langCode:            LangJA,
			langButtonText:      "日本語 ▾",
			winTitle:            "Anertia — ゼロ慣性ストレージ加速インストーラー",
			heroSubtitle:        "HDD のシーク遅延を解消 · Windows 10/11 オンライン導入 & WinPE オフライン注入",
			secStatus:           "環境とアクセラレーター状態",
			secOfflineInfo:      "オフライン対象システム検証",
			btnRefresh:          "更新",
			badgeAdmin:          "管理者権限",
			badgeStdUser:        "標準ユーザー (自動昇格)",
			badgeWinPE:          "WinPE モード",
			lblOS:               "OS 環境",
			lblArch:             "アーキテクチャ",
			osWinPE:             "Windows PE オフライン環境",
			itemEngine:          "カーネルエンジン",
			itemCachePool:       "メモリキャッシュ",
			itemPowerSafety:     "電源保護ポリシー",
			itemBootAccel:       "起動とログ",
			stActiveFmt:         "稼働中 (v%d.%d.%d)",
			stRegistered:        "登録済み・停止中",
			stNotInstalled:      "未インストール",
			stStandby:           "待機中",
			stDrivesFmt:         "%d ボリューム · %.1f / %.1f GB",
			stPwrSmartBat:       "バッテリー/UPS 保護 (15秒)",
			stPwrSafeDesk:       "デスクトップ安全 (3秒)",
			stPwrLowBat:         "低残量・即時書込み",
			stPwrAuto:           "自動最適化",
			stBootHotPack:       "先読みを開始",
			stBootJournal:       "書き込みログ接続済み",
			stBootRecovery:      "起動時の復旧未完了",
			stUnavailable:       "状態を取得できません",
			stVersionMismatch:   "ドライバーの版が不一致",
			stPaused:            "一時停止中",
			itemTargetVol:       "対象システム",
			itemArchGuard:       "アーキテクチャ検証",
			itemSysRegistry:     "システムレジストリ",
			itemDeployType:      "注入方式",
			stArchMatched:       "%s 一致",
			stArchMismatch:      "不一致をブロック",
			stArchFolder:        "オフラインフォルダー",
			stRegReady:          "準備完了",
			stRegMissing:        "未検出",
			stModeDrive:         "WinPE ボリューム",
			stModeFolder:        "オフラインイメージ",
			stNoneSelected:      "未選択",
			secDeployment:       "導入モードと設定",
			modeLiveTab:         "現在の Windows (オンライン)",
			modeOfflineTab:      "WinPE / オフライン注入",
			lblTargetDrive:      "対象パス",
			btnBrowse:           "参照...",
			btnRescan:           "再スキャン",
			lblPowerProfile:     "電源保護プロファイル",
			pwrAuto:             "自動 (推奨)",
			pwrPerf:             "パフォーマンス",
			pwrSafe:             "デスクトップ安全",
			pwrDescAuto:         "ノートPC/UPSは15秒統合、デスクトップは3秒保護、低残量時は即時書込みへ自動切替",
			pwrDescPerf:         "ランダム書込みを最大15秒統合しHDD応答を高速化（バッテリー・UPS搭載機向け）",
			pwrDescSafe:         "3秒サイクルと外周シーケンシャルログで、高速化と停電時の安全性を両立",
			chkSecondaryHDD:     "他の内蔵 HDD ボリュームも加速する（SSD / NVMe は自動で除外）",
			chkTestSigning:      "テスト証明書を登録しテスト署名モードを有効化（セキュアブート無効が必要）",
			chkForceAllDisks:    "SSD や仮想ディスクでも強制有効化する（VM 検証用）",
			btnInstall:          "インストール",
			btnReinstall:        "再インストール",
			btnInjectOffline:    "オフライン注入",
			btnUninstall:        "アンインストール",
			btnRemoveOffline:    "オフライン削除",
			btnDiagnose:         "診断",
			btnClose:            "閉じる",
			footerHint:          "ゼロ慣性ストレージ加速エンジン · Windows 10/11 & WinPE 対応",
			browseTitle:         "オフライン Windows のルートドライブ (例: D:\\) またはイメージフォルダーを選択:",
			confirmUninstall:    "現在のシステムから Anertia をアンインストールしますか？（再起動後に完全解除されます）",
			confirmRemoveFmt:    "オフライン対象「%s」から Anertia を削除しますか？",
			confirmTitle:        "確認",
			popupErrTitle:       "エラー",
			popupDoneTitle:      "完了",
			popupErrBody:        "処理中にエラーが発生しました。下部のログをご確認ください。",
			popupDoneLive:       "Anertia のインストールが完了しました。再起動すると加速が開始されます。",
			popupDoneOffline:    "オフラインシステムへの注入が完了しました。次回起動時から自動で有効になります。",
			popupDoneUninstall:  "アンインストールが完了しました。再起動後に反映されます。",
			popupDoneRemove:     "オフライン対象から Anertia を正常に削除しました。",
			logReadyLive:        "準備完了。「インストール」を押すか、「WinPE / オフライン注入」に切り替えてください。",
			logReadyWinPE:       "WinPE 環境を自動検出しました。対象 Windows ドライブを選択して注入してください。",
			logNeedAdmin:        "標準ユーザーで実行中です。操作時に管理者権限への昇格をリクエストします。",
			logRescanDone:       "ディスクをスキャンしました：%d 件の Windows インストールを検出。",
			logBrowseChosen:     "オフライン対象を選択しました：%s",
			logBrowseNoShell:    "この WinPE 環境ではフォルダー参照ダイアログが利用できません。",
			logUnpacking:        "内蔵の署名済みドライバーパッケージを検証しています...",
			logUnpackErr:        "パッケージ検証エラー：%v",
			logLiveInstalling:   "現在の Windows に Anertia エンジンをインストールしています...",
			logLiveDone:         "インストール完了！Windows を再起動するとカーネル加速が開始されます。",
			logLiveFail:         "インストール失敗：%v",
			logOfflineInjecting: "オフライン対象「%s」へ Anertia を注入しています...",
			logOfflineStaging:   "ステージングフォルダーを検出しました。ホストの起動設定を変更せずレジストリのみ更新します。",
			logOfflineDone:      "オフライン注入が完了しました！初回起動時から自動で有効になります。",
			logOfflineFail:      "オフライン注入失敗：%v",
			logUninstalling:     "キャッシュを書き戻し、Anertia をアンインストールしています...",
			logUninstallDone:    "アンインストール完了。再起動後にドライバーが完全に解除されます。",
			logUninstallFail:    "アンインストール失敗：%v",
			logRemovingOffline:  "オフライン対象「%s」から Anertia を削除しています...",
			logRemoveDone:       "オフライン対象「%s」から Anertia を完全に削除しました。",
			logRemoveFail:       "オフライン削除失敗：%v",
			logDiagSummary:      "診断結果：エンジン v%d.%d.%d 稼働中 | 対象 %d ボリューム | キャッシュ %.0f / %.0f MB",
			logDiagVolFmt:       "  · ディスク %d パーティション %d：キャッシュ %.0f MB | ヒット %d | 書込み統合 %d | 遅延 %d ms",
			logDiagNotRunning:   "Anertia カーネルエンジンは現在稼働していません。",
			logDiagRecovery:     "ディスク %d パーティション %d の起動時の復旧が未完了です。元のボリュームと書き込みログを保存し、オフラインで確認してください。",
			errMissingTarget:    "有効なオフライン Windows ドライブまたはフォルダーを選択してください。",
			errMissingHive:      "対象「%s」に Windows システムレジストリが見つかりません。",
			errArchMismatchFmt:  "アーキテクチャ不一致：対象は %s ですが、本インストーラーは %s 用です。",
		}

	case LangKO:
		return uiStrings{
			langCode:            LangKO,
			langButtonText:      "한국어 ▾",
			winTitle:            "Anertia — 무관성 스토리지 가속 설치 프로그램",
			heroSubtitle:        "HDD 탐색 지연 제거 · Windows 10/11 실시간 설치 및 WinPE 오프라인 주입",
			secStatus:           "시스템 환경 및 가속 상태",
			secOfflineInfo:      "오프라인 대상 시스템 검증",
			btnRefresh:          "새로고침",
			badgeAdmin:          "관리자 권한",
			badgeStdUser:        "표준 사용자 (자동 승격)",
			badgeWinPE:          "WinPE 유지관리",
			lblOS:               "운영체제",
			lblArch:             "아키텍처",
			osWinPE:             "Windows PE 오프라인 환경",
			itemEngine:          "커널 가속 엔진",
			itemCachePool:       "메모리 캐시 풀",
			itemPowerSafety:     "전원 보호 정책",
			itemBootAccel:       "부팅 및 로그",
			stActiveFmt:         "실행 중 (v%d.%d.%d)",
			stRegistered:        "등록됨, 미실행",
			stNotInstalled:      "미설치",
			stStandby:           "대기 중",
			stDrivesFmt:         "%d개 볼륨 · %.1f / %.1f GB",
			stPwrSmartBat:       "배터리/UPS 보호 (15초)",
			stPwrSafeDesk:       "데스크톱 안전 (3초)",
			stPwrLowBat:         "저전력 즉시 쓰기",
			stPwrAuto:           "스마트 자동",
			stBootHotPack:       "미리 읽기 시작",
			stBootJournal:       "쓰기 로그 연결됨",
			stBootRecovery:      "부팅 복구 미완료",
			stUnavailable:       "상태 확인 불가",
			stVersionMismatch:   "드라이버 버전 불일치",
			stPaused:            "일시 중지됨",
			itemTargetVol:       "대상 위치",
			itemArchGuard:       "아키텍처 검증",
			itemSysRegistry:     "시스템 레지스트리",
			itemDeployType:      "주입 방식",
			stArchMatched:       "%s 일치 확인",
			stArchMismatch:      "아키텍처 불일치 차단",
			stArchFolder:        "오프라인 이미지 폴더",
			stRegReady:          "준비됨",
			stRegMissing:        "찾을 수 없음",
			stModeDrive:         "WinPE 시스템 볼륨",
			stModeFolder:        "오프라인 스테이징 폴더",
			stNoneSelected:      "선택 안 됨",
			secDeployment:       "배포 모드 및 옵션",
			modeLiveTab:         "현재 실행 중인 Windows",
			modeOfflineTab:      "WinPE / 오프라인 주입",
			lblTargetDrive:      "대상 경로",
			btnBrowse:           "찾아보기...",
			btnRescan:           "다시 스캔",
			lblPowerProfile:     "전원 보호 프로필",
			pwrAuto:             "스마트 자동",
			pwrPerf:             "성능 우선",
			pwrSafe:             "데스크톱 안전",
			pwrDescAuto:         "노트북/UPS는 15초 병합, 데스크톱은 3초 안전 쓰기, 배터리 부족 시 즉시 기록",
			pwrDescPerf:         "랜덤 쓰기를 15초간 최대로 병합 (배터리 또는 UPS가 있는 시스템에 권장)",
			pwrDescSafe:         "3초 주기 및 외곽 순차 로그를 사용하여 응답 속도와 정전 안전성 확보",
			chkSecondaryHDD:     "보조 하드 드라이브도 함께 가속 (SSD / NVMe 자동 제외)",
			chkTestSigning:      "테스트 서명 인증서 설치 및 테스트 모드 활성화 (보안 부팅 해제 필요)",
			chkForceAllDisks:    "SSD 및 가상 디스크에서도 강제 활성화 (VM 테스트용)",
			btnInstall:          "설치하기",
			btnReinstall:        "다시 설치",
			btnInjectOffline:    "오프라인 주입",
			btnUninstall:        "제거하기",
			btnRemoveOffline:    "오프라인 제거",
			btnDiagnose:         "상태 진단",
			btnClose:            "닫기",
			footerHint:          "무관성 스토리지 가속 엔진 · Windows 10/11 및 WinPE 네이티브 지원",
			browseTitle:         "오프라인 Windows 루트 드라이브(예: D:\\) 또는 이미지 폴더 선택:",
			confirmUninstall:    "현재 시스템에서 Anertia를 제거하시겠습니까? 모든 캐시를 안전하게 기록한 후 제거됩니다.",
			confirmRemoveFmt:    "오프라인 대상 「%s」에서 Anertia를 제거하시겠습니까?",
			confirmTitle:        "작업 확인",
			popupErrTitle:       "작업 실패",
			popupDoneTitle:      "작업 완료",
			popupErrBody:        "처리 중 오류가 발생했습니다. 아래 로그를 확인해 주세요.",
			popupDoneLive:       "Anertia 설치가 완료되었습니다. 재부팅 후 가속이 활성화됩니다.",
			popupDoneOffline:    "오프라인 시스템 주입이 완료되었습니다. 첫 부팅 시 자동으로 활성화됩니다.",
			popupDoneUninstall:  "제거가 완료되었습니다. 재부팅 후 적용됩니다.",
			popupDoneRemove:     "오프라인 대상에서 Anertia를 안전하게 제거했습니다.",
			logReadyLive:        "준비 완료. 「설치하기」를 클릭하거나 「WinPE / 오프라인 주입」으로 전환하세요.",
			logReadyWinPE:       "WinPE 환경이 자동 감지되었습니다. 대상 Windows 드라이브를 선택해 주입하세요.",
			logNeedAdmin:        "표준 사용자 상태입니다. 설치 또는 제거 시 자동으로 관리자 권한을 요청합니다.",
			logRescanDone:       "디스크 스캔 완료: %d개의 오프라인 Windows 설치를 찾았습니다.",
			logBrowseChosen:     "오프라인 대상 경로가 선택되었습니다: %s",
			logBrowseNoShell:    "현재 WinPE 환경에서는 폴더 선택 창을 지원하지 않습니다.",
			logUnpacking:        "내장된 서명 드라이버 패키지를 확인하는 중...",
			logUnpackErr:        "패키지 확인 실패: %v",
			logLiveInstalling:   "현재 Windows 시스템에 Anertia 엔진을 설치하는 중...",
			logLiveDone:         "설치 완료! Windows를 재부팅하면 즉시 커널 가속이 시작됩니다.",
			logLiveFail:         "설치 실패: %v",
			logOfflineInjecting: "오프라인 대상 「%s」에 Anertia를 주입하는 중...",
			logOfflineStaging:   "이미지 폴더 감지됨: 호스트 부팅 설정을 변경하지 않고 대상 레지스트리만 업데이트합니다.",
			logOfflineDone:      "오프라인 주입 완료! 대상 시스템 부팅 시 자동으로 활성화됩니다.",
			logOfflineFail:      "오프라인 주입 실패: %v",
			logUninstalling:     "캐시를 디스크에 기록하고 Anertia를 안전하게 제거하는 중...",
			logUninstallDone:    "제거 완료! 재부팅하면 기본 디스크 스택으로 복원됩니다.",
			logUninstallFail:    "제거 실패: %v",
			logRemovingOffline:  "오프라인 대상 「%s」에서 Anertia를 제거하는 중...",
			logRemoveDone:       "오프라인 대상 「%s」에서 Anertia를 완전히 제거했습니다.",
			logRemoveFail:       "오프라인 제거 실패: %v",
			logDiagSummary:      "진단 완료: 엔진 v%d.%d.%d 실행 중 | %d개 볼륨 가속 | 캐시 %.0f / %.0f MB",
			logDiagVolFmt:       "  · 디스크 %d 파티션 %d: 캐시 %.0f MB | 적중 %d회 | 쓰기 병합 %d회 | 지연 %d ms",
			logDiagNotRunning:   "현재 시스템에서 Anertia 엔진이 실행 중이지 않습니다.",
			logDiagRecovery:     "디스크 %d 파티션 %d에서 부팅 복구를 완료하지 못했습니다. 원본 볼륨과 쓰기 로그를 보존하고 오프라인에서 확인하세요.",
			errMissingTarget:    "올바른 오프라인 Windows 드라이브 또는 폴더를 선택하세요.",
			errMissingHive:      "대상 위치 「%s」에서 Windows 시스템 레지스트리를 찾을 수 없습니다.",
			errArchMismatchFmt:  "아키텍처 불일치: 대상 시스템은 %s이지만 이 설치 파일은 %s용입니다.",
		}

	default: // English
		return uiStrings{
			langCode:            LangEN,
			langButtonText:      "English ▾",
			winTitle:            "Anertia — Zero-Inertia Storage Accelerator",
			heroSubtitle:        "Eliminate mechanical seek lag · Live Windows 10/11 & WinPE Offline Installer",
			secStatus:           "Environment & Accelerator Status",
			secOfflineInfo:      "Offline Target Inspection",
			btnRefresh:          "Refresh",
			badgeAdmin:          "Administrator",
			badgeStdUser:        "Standard User (Auto-UAC)",
			badgeWinPE:          "WinPE Mode",
			lblOS:               "OS Build",
			lblArch:             "Architecture",
			osWinPE:             "Windows PE Maintenance Environment",
			itemEngine:          "Kernel Engine",
			itemCachePool:       "Elastic RAM Cache",
			itemPowerSafety:     "Power Protection",
			itemBootAccel:       "Boot and journal",
			stActiveFmt:         "Active (v%d.%d.%d)",
			stRegistered:        "Registered, inactive",
			stNotInstalled:      "Not Installed",
			stStandby:           "Standby",
			stDrivesFmt:         "%d Drive(s) · %.1f / %.1f GB",
			stPwrSmartBat:       "Battery / UPS (15s)",
			stPwrSafeDesk:       "Safe Desktop (3s)",
			stPwrLowBat:         "Low-Battery Direct",
			stPwrAuto:           "Smart Adaptive",
			stBootHotPack:       "Prefetch started",
			stBootJournal:       "Journal attached",
			stBootRecovery:      "Recovery incomplete",
			stUnavailable:       "Status unavailable",
			stVersionMismatch:   "Driver mismatch",
			stPaused:            "Paused",
			itemTargetVol:       "Target System",
			itemArchGuard:       "Architecture Check",
			itemSysRegistry:     "System Registry",
			itemDeployType:      "Injection Target",
			stArchMatched:       "%s Matched",
			stArchMismatch:      "Mismatch Blocked",
			stArchFolder:        "Offline Image Folder",
			stRegReady:          "Ready",
			stRegMissing:        "Not Found",
			stModeDrive:         "WinPE System Drive",
			stModeFolder:        "Offline Staging Folder",
			stNoneSelected:      "Not Selected",
			secDeployment:       "Deployment Mode & Settings",
			modeLiveTab:         "Live Windows (This PC)",
			modeOfflineTab:      "WinPE / Offline Image",
			lblTargetDrive:      "Target Path",
			btnBrowse:           "Browse...",
			btnRescan:           "Rescan",
			lblPowerProfile:     "Power Protection",
			pwrAuto:             "Smart Auto",
			pwrPerf:             "Performance",
			pwrSafe:             "Safe Desktop",
			pwrDescAuto:         "Laptops & UPS use 15s write coalescing; desktops use 3s journaled safety; low battery flushes immediately",
			pwrDescPerf:         "Maximizes random-write absorption with 15s coalescing (recommended with battery or UPS)",
			pwrDescSafe:         "Commits every 3s with outer-track sequential journaling for balanced speed and power safety",
			chkSecondaryHDD:     "Also accelerate secondary hard drives (SSDs & NVMe are skipped automatically)",
			chkTestSigning:      "Install community test certificate & enable Test Mode (requires Secure Boot off)",
			chkForceAllDisks:    "Enable on SSDs & virtual disks (for VM testing only)",
			btnInstall:          "Install",
			btnReinstall:        "Reinstall",
			btnInjectOffline:    "Inject Offline",
			btnUninstall:        "Uninstall",
			btnRemoveOffline:    "Remove Offline",
			btnDiagnose:         "Check Status",
			btnClose:            "Close",
			footerHint:          "Zero-Inertia Storage Engine · Native Windows 10/11 & WinPE",
			browseTitle:         "Select an offline Windows drive root (e.g. D:\\) or staged image directory:",
			confirmUninstall:    "Uninstall Anertia from this PC? All pending cache data will be flushed cleanly before removal.",
			confirmRemoveFmt:    "Remove Anertia driver and configuration from offline target '%s'?",
			confirmTitle:        "Confirm Action",
			popupErrTitle:       "Action Failed",
			popupDoneTitle:      "Action Complete",
			popupErrBody:        "An error occurred during the operation. See the status log below for details.",
			popupDoneLive:       "Anertia has been installed. Restart Windows to activate kernel acceleration.",
			popupDoneOffline:    "Anertia has been injected into the offline image. Acceleration activates on first boot.",
			popupDoneUninstall:  "Anertia has been uninstalled. Restart Windows to complete driver unload.",
			popupDoneRemove:     "Anertia has been cleanly removed from the offline target.",
			logReadyLive:        "Ready. Click 'Install' for this PC, or switch to 'WinPE / Offline Image'.",
			logReadyWinPE:       "WinPE environment detected. Choose a target Windows drive and click 'Inject Offline'.",
			logNeedAdmin:        "Running as standard user. Administrator approval will be requested when installing.",
			logRescanDone:       "Drive scan complete: detected %d offline Windows installation(s).",
			logBrowseChosen:     "Selected offline target path: %s",
			logBrowseNoShell:    "Folder picker is unavailable in minimal WinPE; use 'Rescan' to select a drive.",
			logUnpacking:        "Verifying and preparing embedded signed driver bundle...",
			logUnpackErr:        "Failed to prepare driver bundle: %v",
			logLiveInstalling:   "Installing Anertia kernel engine and companion service to this PC...",
			logLiveDone:         "Installation succeeded! Restart Windows to activate acceleration.",
			logLiveFail:         "Installation failed: %v",
			logOfflineInjecting: "Injecting Anertia into offline Windows target '%s'...",
			logOfflineStaging:   "Staging folder detected: skipping host boot configuration and updating target hives only.",
			logOfflineDone:      "Offline injection complete! Acceleration will activate on next boot.",
			logOfflineFail:      "Offline injection failed: %v",
			logUninstalling:     "Flushing pending cache and uninstalling Anertia from this PC...",
			logUninstallDone:    "Uninstall succeeded! Restart Windows to complete removal.",
			logUninstallFail:    "Uninstall failed: %v",
			logRemovingOffline:  "Removing Anertia from offline target '%s'...",
			logRemoveDone:       "Cleanly removed Anertia from offline target '%s'.",
			logRemoveFail:       "Offline removal failed: %v",
			logDiagSummary:      "Engine v%d.%d.%d running | %d active volume(s) | Cache %.0f / %.0f MB",
			logDiagVolFmt:       "  · Disk %d Partition %d: Cache %.0f MB | Read Hits %d | Writes Coalesced %d | Defer %d ms",
			logDiagNotRunning:   "Anertia kernel engine is not currently running on this PC.",
			logDiagRecovery:     "Disk %d partition %d did not complete boot recovery. Keep the original volume and write journal for offline checks.",
			errMissingTarget:    "Please select a valid offline Windows drive or directory.",
			errMissingHive:      "No Windows system registry hive found under '%s'.",
			errArchMismatchFmt:  "Architecture mismatch: target Windows is %s, while this installer is built for %s.",
		}
	}
}
