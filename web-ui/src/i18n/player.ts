import type { Locale } from "../lib/locale";

type TranslationDict = Record<string, string>;

const base: TranslationDict = {
  // Page title and headers
  title: "rtp2httpd Player",
  error: "Error",
  retry: "Retry",

  // Header controls
  hideSidebar: "Hide Sidebar",
  showSidebar: "Show Sidebar",
  goLive: "Go Live",

  // Sidebar tabs
  channels: "Channels",
  programGuide: "Program Guide",

  // Channel list
  searchChannels: "Search channels...",
  allChannels: "All",
  expandGroups: "Show all groups",
  collapseGroups: "Collapse groups",
  catchup: "Catchup",
  catchupSupported: "Catchup supported",
  mediaLinkCopied: "Media link copied",
  copyMediaLinkFailed: "Could not copy the media link",
  copyMediaLinkUnavailable: "No media link available for this item",

  // EPG view
  noEpgAvailable: "No program guide available for this channel",
  onAir: "On Air",
  replay: "Replay",
  nowPlaying: "Now Playing",
  excellentProgram: "Excellent Program",

  // EPG timeline band
  epgTimelineLabel: "Program timeline",
  epgPanEarlier: "Earlier",
  epgPanLater: "Later",
  epgBackToPlayback: "Back to playback",
  epgNotAiredYet: "This program has not started yet",
  epgCatchupUnsupported: "This channel has no catch-up source",
  epgNoCatchup: "No catch-up",
  epgPlayFromStart: "Play from start",

  // Video player
  selectChannelToWatch: "Select a channel to start watching",
  loadingVideo: "Loading...",
  playbackError: "Playback Error",
  clickToPlay: "Click to Play",
  autoplayBlocked: "Browser requires user interaction to start playback",
  playingInPictureInPicture: "Video is playing in Picture-in-Picture",

  // Errors
  failedToLoadPlaylist: "Failed to load playlist",
  emptyPlaylist: "No playable channels were found in the playlist",
  playlistLoadEyebrow: "M3U playlist",
  playlistLoadTitle: "Playlist is not ready yet",
  playlistLoadDescription:
    "The Player loads channels from /playlist.m3u, but the playlist is unavailable right now. Configure an M3U playlist, then retry.",
  playlistErrorChecklist: "Check your M3U setup",
  playlistErrorHintReachable: "Make sure the external M3U URL is reachable by rtp2httpd.",
  playlistErrorHintFormat: "Confirm the playlist contains valid #EXTINF entries and channel URLs.",
  m3uIntegrationGuide: "View M3U setup guide",
  playlistEndpoint: "Playlist endpoint",
  technicalDetails: "Technical details",
  noCatchupSupport: "This channel does not support catchup playback",
  noRewindSupport: "This channel does not support rewind",
  codecError: "Unsupported video/audio codec. Your browser cannot decode this stream.",
  codecSuggestion:
    "Update your browser or try another browser or device. You can also watch this channel in an external player.",
  hevcCodecError: "This device or browser cannot decode HEVC (H.265) video.",
  hevcWindowsSuggestion:
    "Install HEVC Video Extensions from the Microsoft Store, then fully quit and reopen your browser. If it still fails, update to the latest Edge or Chrome and make sure your graphics card and driver support HEVC hardware decoding.",
  hevcMacSuggestion: "Use Safari, or the latest Chrome or Edge on macOS 11 or later.",
  hevcSuggestion:
    "Use the latest Chrome, Edge or Safari on a device with HEVC hardware decoding, or watch this channel in an external player that supports HEVC.",
  hevcExtensionLink: "Get HEVC Video Extensions from the Microsoft Store",
  audioCodecError: "This browser does not support the audio codec. Video will continue without sound.",
  dismiss: "Dismiss",
  mseNotSupported: "Your browser does not support MSE (Media Source Extensions)",
  failedToPlay: "Failed to play",
  upstreamRequestFailed: "Upstream stream request failed",
  upstreamRequestFailedDescription:
    "The player could not load this stream from rtp2httpd. The server may be unavailable or have returned an unsuccessful HTTP response.",
  httpStatus: "HTTP status",
  requestUrl: "Request URL",
  suggestedAction: "What to check",
  upstreamRequestFailedSuggestion:
    "Check that the upstream service is reachable and the channel URL and credentials are valid. Review the rtp2httpd logs, then retry.",

  // Rewind buttons
  rewind30m: "-30m",
  rewind1h: "-1h",
  rewind3h: "-3h",

  // Time format (for screen readers and accessibility)
  minutes: "min",

  // Progress bar
  live: "LIVE",
  seekTo: "Seek to position",

  // Player controls
  play: "Play",
  pause: "Pause",
  mute: "Mute",
  unmute: "Unmute",
  previousChannel: "Previous channel",
  nextChannel: "Next channel",
  fullscreen: "Fullscreen",
  exitFullscreen: "Exit Fullscreen",
  pictureInPicture: "Picture in Picture",
  mediaInfoLabel: "Media information",
  mediaInfoVideoCodec: "Video codec",
  mediaInfoResolution: "Resolution",
  mediaInfoFrameRate: "Frame rate",
  mediaInfoDynamicRange: "Dynamic range",
  mediaInfoAudioCodec: "Audio codec",
  mediaInfoAudioChannels: "Audio channels",
  mediaInfoMono: "Mono",
  mediaInfoStereo: "Stereo",
  mediaInfoChannels: "channels",
  mediaInfoAdvertisedBitrate: "Advertised bitrate",
  mediaInfoMeasuredBitrate: "Measured bitrate",

  // Relative dates
  today: "Today",
  yesterday: "Yesterday",
  tomorrow: "Tomorrow",
  dayBeforeYesterday: "2 days ago",

  // Source selector
  source: "Source",
  sourceFallback: "Trying next source...",

  // Settings
  settings: "Settings",
  language: "Language",
  theme: "Theme",
  themeAuto: "Auto",
  themeLight: "Light",
  themeDark: "Dark",
  appearance: "Interface style",
  appearanceFancy: "Fancy",
  appearanceSimple: "Simple",
  pictureInPictureMode: "PiP mode",
  pictureInPictureModeFull: "Full",
  pictureInPictureModeSimple: "Compact",
  seamlessSwitch: "Seamless switch",
  resolutionLimitHint: "Options below apply to ≤1080p only",
  deinterlace: "Auto Deinterlacing",
  pictureEnhancement: "Video Enhancement",

  // Casting to a TV
  cast: "Cast to TV",
  castPickDevice: "Choose a device",
  castSearching: "Looking for devices...",
  castSearchAgain: "Search again",
  castNoDevices: "No devices found",
  castNoDevicesHint: "Turn the TV on and connect it to the same local network as rtp2httpd.",
  castInUse: "Playing",
  castConnected: "Connected",
  castPickHint: "The TV plays the channel by itself and keeps playing when this page is closed.",
  castingTo: "Casting to",
  castStateRestoring: "Checking the TV...",
  castStateConnecting: "Connecting...",
  castStateBuffering: "Loading on the TV...",
  castStatePlaying: "Playing on the TV",
  castStatePaused: "Paused on the TV",
  castStateStopping: "Stopping...",
  castStateStopped: "Stopped",
  castStateFailed: "Casting failed",
  castStop: "Stop casting",
  castRestart: "Cast again",
  castPlayHere: "Play here",
  castChangeDevice: "Change device",
  castLiveOnly: "Only live channels can be cast",
  castErrorUnreachable: "The TV cannot be reached. Check that it is turned on.",
  castErrorTimeout: "The TV did not respond in time.",
  castErrorRejected: "The TV refused to play this channel.",
  castErrorFormat: "The TV does not support the format of this channel.",
  castErrorPlaybackFailed: "The TV could not play this channel. Try another source.",
  castErrorLost: "The connection to the TV was lost.",
  castErrorStopFailed: "The TV did not confirm the stop and may still be playing.",
  castErrorNoListener: "rtp2httpd does not listen on the network the TV is connected to.",
  castErrorSource: "This source cannot be cast. Try another source.",
  castErrorNotReady: "rtp2httpd is still loading the playlist. Try again in a moment.",
  castErrorForbidden: "rtp2httpd rejected the request. Reload the page and try again.",
  castErrorNetwork: "rtp2httpd cannot be reached.",
  castErrorUnknown: "Casting failed.",
};

const zhHans: TranslationDict = {
  // 页面标题和头部
  title: "rtp2httpd 播放器",
  error: "错误",
  retry: "重试",

  // 头部控制
  hideSidebar: "隐藏侧边栏",
  showSidebar: "显示侧边栏",
  goLive: "返回直播",

  // 侧边栏标签
  channels: "频道",
  programGuide: "节目单",

  // 频道列表
  searchChannels: "搜索频道...",
  allChannels: "全部",
  expandGroups: "展开全部分组",
  collapseGroups: "收起分组",
  catchup: "回看",
  catchupSupported: "支持回看",
  mediaLinkCopied: "已复制媒体直链",
  copyMediaLinkFailed: "复制媒体直链失败",
  copyMediaLinkUnavailable: "该项没有可复制的媒体直链",

  // EPG 视图
  noEpgAvailable: "此频道暂无节目单",
  onAir: "直播中",
  replay: "回放",
  nowPlaying: "正在播放",
  excellentProgram: "精彩节目",

  // EPG timeline band
  epgTimelineLabel: "节目时间轴",
  epgPanEarlier: "向前",
  epgPanLater: "向后",
  epgBackToPlayback: "回到播放位置",
  epgNotAiredYet: "该节目尚未播出",
  epgCatchupUnsupported: "该频道没有回看源",
  epgNoCatchup: "无回看",
  epgPlayFromStart: "从头播放",

  // 视频播放器
  selectChannelToWatch: "选择一个频道开始观看",
  loadingVideo: "加载中...",
  playbackError: "播放错误",
  clickToPlay: "点击播放",
  autoplayBlocked: "浏览器需要用户交互才能开始播放",
  playingInPictureInPicture: "视频正在画中画模式下播放",

  // 错误信息
  failedToLoadPlaylist: "加载播放列表失败",
  emptyPlaylist: "播放列表中没有可播放频道",
  playlistLoadEyebrow: "M3U 播放列表",
  playlistLoadTitle: "播放列表还没有准备好",
  playlistLoadDescription:
    "播放器会从 /playlist.m3u 加载频道，但当前无法获取播放列表。请先配置 M3U 播放列表，然后重试。",
  playlistErrorChecklist: "请检查 M3U 配置",
  playlistErrorHintReachable: "确认外部 M3U 地址可以被 rtp2httpd 正常访问。",
  playlistErrorHintFormat: "确认播放列表包含有效的 #EXTINF 条目和频道地址。",
  m3uIntegrationGuide: "查看 M3U 配置指南",
  playlistEndpoint: "播放列表地址",
  technicalDetails: "错误详情",
  noCatchupSupport: "此频道不支持回看功能",
  noRewindSupport: "此频道不支持时移功能",
  codecError: "不支持的视频/音频编码。您的浏览器无法解码此流。",
  codecSuggestion: "请更新浏览器，或换用其他浏览器或设备；也可以改用外部播放器观看此频道。",
  hevcCodecError: "此设备或浏览器不支持 HEVC (H.265) 视频解码。",
  hevcWindowsSuggestion:
    "请从 Microsoft Store 安装「HEVC 视频扩展」，然后完全退出并重新打开浏览器。如仍无法播放，请更新到最新版 Edge 或 Chrome，并确认显卡及驱动支持 HEVC 硬件解码。",
  hevcMacSuggestion: "请使用 Safari，或在 macOS 11 及以上版本使用最新版 Chrome / Edge。",
  hevcSuggestion:
    "请在支持 HEVC 硬件解码的设备上使用最新版 Chrome、Edge 或 Safari，或改用支持 HEVC 的外部播放器观看此频道。",
  hevcExtensionLink: "前往 Microsoft Store 获取 HEVC 视频扩展",
  audioCodecError: "浏览器不支持此音频编码，视频将继续无声播放。",
  dismiss: "关闭",
  mseNotSupported: "您的浏览器不支持 MSE (媒体源扩展)",
  failedToPlay: "播放失败",
  upstreamRequestFailed: "上游流请求失败",
  upstreamRequestFailedDescription: "播放器无法从 rtp2httpd 加载此视频流，服务端可能无法访问或返回了异常的 HTTP 响应。",
  httpStatus: "HTTP 状态",
  requestUrl: "请求地址",
  suggestedAction: "建议检查",
  upstreamRequestFailedSuggestion:
    "确认上游服务可以访问，频道地址和鉴权参数有效；查看 rtp2httpd 日志中的上游转发错误，修复后重试。",

  // 时移按钮
  rewind30m: "-30分钟",
  rewind1h: "-1小时",
  rewind3h: "-3小时",

  // 时间格式
  minutes: "分钟",

  // 进度条
  live: "直播",
  seekTo: "跳转到指定位置",

  // 播放器控制
  play: "播放",
  pause: "暂停",
  mute: "静音",
  unmute: "取消静音",
  previousChannel: "上一个频道",
  nextChannel: "下一个频道",
  fullscreen: "全屏",
  exitFullscreen: "退出全屏",
  pictureInPicture: "画中画",
  mediaInfoLabel: "媒体信息",
  mediaInfoVideoCodec: "视频编码",
  mediaInfoResolution: "分辨率",
  mediaInfoFrameRate: "帧率",
  mediaInfoDynamicRange: "动态范围",
  mediaInfoAudioCodec: "音频编码",
  mediaInfoAudioChannels: "音频声道",
  mediaInfoMono: "单声道",
  mediaInfoStereo: "立体声",
  mediaInfoChannels: "声道",
  mediaInfoAdvertisedBitrate: "标称码率",
  mediaInfoMeasuredBitrate: "实测码率",

  // 相对日期
  today: "今天",
  yesterday: "昨天",
  tomorrow: "明天",
  dayBeforeYesterday: "前天",

  // 线路选择
  source: "线路",
  sourceFallback: "正在尝试下一线路...",

  // 设置
  settings: "设置",
  language: "语言",
  theme: "主题",
  themeAuto: "自动",
  themeLight: "浅色",
  themeDark: "深色",
  appearance: "界面风格",
  appearanceFancy: "Fancy",
  appearanceSimple: "Simple",
  pictureInPictureMode: "画中画模式",
  pictureInPictureModeFull: "完整",
  pictureInPictureModeSimple: "简洁",
  seamlessSwitch: "无缝换台",
  resolutionLimitHint: "以下选项仅 1080p 及以下生效",
  deinterlace: "自动反交错",
  pictureEnhancement: "画质增强",

  // 投屏
  cast: "投屏到电视",
  castPickDevice: "选择投屏设备",
  castSearching: "正在查找设备...",
  castSearchAgain: "重新查找",
  castNoDevices: "没有找到设备",
  castNoDevicesHint: "请打开电视，并确认它与 rtp2httpd 在同一局域网。",
  castInUse: "播放中",
  castConnected: "已连接",
  castPickHint: "电视会自行播放频道，关闭此页面后仍会继续。",
  castingTo: "正在投屏到",
  castStateRestoring: "正在确认电视状态...",
  castStateConnecting: "正在连接...",
  castStateBuffering: "电视正在加载...",
  castStatePlaying: "正在电视上播放",
  castStatePaused: "电视已暂停",
  castStateStopping: "正在停止...",
  castStateStopped: "已停止",
  castStateFailed: "投屏失败",
  castStop: "停止投屏",
  castRestart: "重新投屏",
  castPlayHere: "在此播放",
  castChangeDevice: "切换设备",
  castLiveOnly: "投屏仅支持直播",
  castErrorUnreachable: "无法连接电视，请确认电视已开机。",
  castErrorTimeout: "电视没有及时响应。",
  castErrorRejected: "电视拒绝播放此频道。",
  castErrorFormat: "电视不支持此频道的格式。",
  castErrorPlaybackFailed: "电视无法播放此频道，请尝试其他线路。",
  castErrorLost: "与电视的连接已断开。",
  castErrorStopFailed: "电视没有确认停止，可能仍在播放。",
  castErrorNoListener: "rtp2httpd 没有监听电视所在的网络。",
  castErrorSource: "此线路无法投屏，请尝试其他线路。",
  castErrorNotReady: "rtp2httpd 仍在加载播放列表，请稍后重试。",
  castErrorForbidden: "rtp2httpd 拒绝了请求，请刷新页面后重试。",
  castErrorNetwork: "无法连接 rtp2httpd。",
  castErrorUnknown: "投屏失败。",
};

// 繁體中文（偏好香港用語）
const zhHant: TranslationDict = {
  // 頁面標題和頭部
  title: "rtp2httpd - 播放器",
  error: "錯誤",
  retry: "重試",

  // 頭部控制
  hideSidebar: "隱藏側邊欄",
  showSidebar: "顯示側邊欄",
  goLive: "返回直播",

  // 側邊欄標籤
  channels: "頻道",
  programGuide: "節目表",

  // 頻道列表
  searchChannels: "搜尋頻道...",
  allChannels: "全部",
  expandGroups: "展開全部分組",
  collapseGroups: "收起分組",
  catchup: "回看",
  catchupSupported: "支援回看",
  mediaLinkCopied: "已複製媒體直鏈",
  copyMediaLinkFailed: "複製媒體直鏈失敗",
  copyMediaLinkUnavailable: "該項沒有可複製的媒體直鏈",

  // EPG 視圖
  noEpgAvailable: "此頻道暫無節目表",
  onAir: "直播中",
  replay: "重播",
  nowPlaying: "正在播放",
  excellentProgram: "精彩節目",

  // EPG timeline band
  epgTimelineLabel: "節目時間軸",
  epgPanEarlier: "向前",
  epgPanLater: "向後",
  epgBackToPlayback: "回到播放位置",
  epgNotAiredYet: "該節目尚未播出",
  epgCatchupUnsupported: "此頻道沒有回看來源",
  epgNoCatchup: "無回看",
  epgPlayFromStart: "從頭播放",

  // 視訊播放器
  selectChannelToWatch: "選擇一個頻道開始觀看",
  loadingVideo: "載入中...",
  playbackError: "播放錯誤",
  clickToPlay: "點擊播放",
  autoplayBlocked: "瀏覽器需要用戶互動才能開始播放",
  playingInPictureInPicture: "影片正在畫中畫模式下播放",

  // 錯誤訊息
  failedToLoadPlaylist: "載入播放列表失敗",
  emptyPlaylist: "播放列表中沒有可播放頻道",
  playlistLoadEyebrow: "M3U 播放列表",
  playlistLoadTitle: "播放列表尚未準備好",
  playlistLoadDescription:
    "播放器會從 /playlist.m3u 載入頻道，但目前無法取得播放列表。請先配置 M3U 播放列表，然後重試。",
  playlistErrorChecklist: "請檢查 M3U 配置",
  playlistErrorHintReachable: "確認外部 M3U 地址可以被 rtp2httpd 正常存取。",
  playlistErrorHintFormat: "確認播放列表包含有效的 #EXTINF 條目和頻道地址。",
  m3uIntegrationGuide: "查看 M3U 配置指南",
  playlistEndpoint: "播放列表地址",
  technicalDetails: "錯誤詳情",
  noCatchupSupport: "此頻道不支援回看功能",
  noRewindSupport: "此頻道不支援時移功能",
  codecError: "不支援的視頻/音頻編碼。您的瀏覽器無法解碼此串流。",
  codecSuggestion: "請更新瀏覽器，或改用其他瀏覽器或裝置；亦可以改用外部播放器觀看此頻道。",
  hevcCodecError: "此裝置或瀏覽器不支援 HEVC (H.265) 視頻解碼。",
  hevcWindowsSuggestion:
    "請從 Microsoft Store 安裝「HEVC 視訊延伸模組」，然後完全結束並重新開啟瀏覽器。如仍無法播放，請更新至最新版 Edge 或 Chrome，並確認顯示卡及驅動程式支援 HEVC 硬件解碼。",
  hevcMacSuggestion: "請使用 Safari，或在 macOS 11 或以上版本使用最新版 Chrome / Edge。",
  hevcSuggestion:
    "請在支援 HEVC 硬件解碼的裝置上使用最新版 Chrome、Edge 或 Safari，或改用支援 HEVC 的外部播放器觀看此頻道。",
  hevcExtensionLink: "前往 Microsoft Store 取得 HEVC 視訊延伸模組",
  audioCodecError: "瀏覽器不支援此音頻編碼，視頻將繼續無聲播放。",
  dismiss: "關閉",
  mseNotSupported: "您的瀏覽器不支援 MSE (媒體來源擴展)",
  failedToPlay: "播放失敗",
  upstreamRequestFailed: "上游串流請求失敗",
  upstreamRequestFailedDescription: "播放器無法從 rtp2httpd 載入此串流，服務端可能無法存取或返回了異常的 HTTP 回應。",
  httpStatus: "HTTP 狀態",
  requestUrl: "請求地址",
  suggestedAction: "建議檢查",
  upstreamRequestFailedSuggestion:
    "確認上游服務可以存取，頻道地址和驗證參數有效；查看 rtp2httpd 日誌中的上游轉發錯誤，修復後重試。",

  // 時移按鈕
  rewind30m: "-30分鐘",
  rewind1h: "-1小時",
  rewind3h: "-3小時",

  // 時間格式
  minutes: "分鐘",

  // 進度條
  live: "直播",
  seekTo: "跳轉到指定位置",

  // 播放器控制
  play: "播放",
  pause: "暫停",
  mute: "靜音",
  unmute: "取消靜音",
  previousChannel: "上一個頻道",
  nextChannel: "下一個頻道",
  fullscreen: "全屏",
  exitFullscreen: "退出全屏",
  pictureInPicture: "畫中畫",
  mediaInfoLabel: "媒體資訊",
  mediaInfoVideoCodec: "視訊編碼",
  mediaInfoResolution: "解像度",
  mediaInfoFrameRate: "幀率",
  mediaInfoDynamicRange: "動態範圍",
  mediaInfoAudioCodec: "音訊編碼",
  mediaInfoAudioChannels: "音訊聲道",
  mediaInfoMono: "單聲道",
  mediaInfoStereo: "立體聲",
  mediaInfoChannels: "聲道",
  mediaInfoAdvertisedBitrate: "標稱碼率",
  mediaInfoMeasuredBitrate: "實測碼率",

  // 相對日期
  today: "今天",
  yesterday: "昨天",
  tomorrow: "明天",
  dayBeforeYesterday: "前天",

  // 線路選擇
  source: "線路",
  sourceFallback: "正在嘗試下一線路...",

  // 設置
  settings: "設定",
  language: "語言",
  theme: "主題",
  themeAuto: "自動",
  themeLight: "淺色",
  themeDark: "深色",
  appearance: "介面風格",
  appearanceFancy: "Fancy",
  appearanceSimple: "Simple",
  pictureInPictureMode: "畫中畫模式",
  pictureInPictureModeFull: "完整",
  pictureInPictureModeSimple: "簡潔",
  seamlessSwitch: "無縫換台",
  resolutionLimitHint: "以下選項僅 1080p 及以下生效",
  deinterlace: "自動反交錯",
  pictureEnhancement: "畫質增強",

  // 投屏
  cast: "投放到電視",
  castPickDevice: "選擇投放裝置",
  castSearching: "正在尋找裝置...",
  castSearchAgain: "重新尋找",
  castNoDevices: "找不到裝置",
  castNoDevicesHint: "請開啟電視，並確認它與 rtp2httpd 在同一區域網絡。",
  castInUse: "播放中",
  castConnected: "已連接",
  castPickHint: "電視會自行播放頻道，關閉此頁面後仍會繼續。",
  castingTo: "正在投放到",
  castStateRestoring: "正在確認電視狀態...",
  castStateConnecting: "正在連接...",
  castStateBuffering: "電視正在載入...",
  castStatePlaying: "正在電視上播放",
  castStatePaused: "電視已暫停",
  castStateStopping: "正在停止...",
  castStateStopped: "已停止",
  castStateFailed: "投放失敗",
  castStop: "停止投放",
  castRestart: "重新投放",
  castPlayHere: "在此播放",
  castChangeDevice: "切換裝置",
  castLiveOnly: "投放僅支援直播",
  castErrorUnreachable: "無法連接電視，請確認電視已開機。",
  castErrorTimeout: "電視沒有及時回應。",
  castErrorRejected: "電視拒絕播放此頻道。",
  castErrorFormat: "電視不支援此頻道的格式。",
  castErrorPlaybackFailed: "電視無法播放此頻道，請嘗試其他線路。",
  castErrorLost: "與電視的連接已中斷。",
  castErrorStopFailed: "電視沒有確認停止，可能仍在播放。",
  castErrorNoListener: "rtp2httpd 沒有監聽電視所在的網絡。",
  castErrorSource: "此線路無法投放，請嘗試其他線路。",
  castErrorNotReady: "rtp2httpd 仍在載入播放列表，請稍後重試。",
  castErrorForbidden: "rtp2httpd 拒絕了請求，請重新整理頁面後重試。",
  castErrorNetwork: "無法連接 rtp2httpd。",
  castErrorUnknown: "投放失敗。",
};

export const translations: Record<Locale, TranslationDict> = {
  en: base,
  "zh-Hans": { ...base, ...zhHans },
  "zh-Hant": { ...base, ...zhHant },
};

export type TranslationKey = keyof typeof base;

export function translate(locale: Locale, key: TranslationKey): string {
  return translations[locale][key] ?? base[key] ?? key;
}
