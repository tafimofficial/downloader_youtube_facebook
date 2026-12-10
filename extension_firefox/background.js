// Firefox MV2 Background Script for Tafim Integration Module with DASH Support

const TAFIM_API = 'http://127.0.0.1:9898/download';

const CATCH_EXTENSIONS = [
  // Compressed / Archives
  '.zip', '.rar', '.7z', '.tar', '.gz', '.bz2', '.iso', '.dmg', '.tgz', '.xz',
  // Executables & Installers
  '.exe', '.msi', '.apk', '.bin', '.deb', '.rpm', '.bat', '.cmd',
  // Media (Audio / Video)
  '.mp4', '.mkv', '.webm', '.avi', '.mov', '.flv', '.wmv', '.m4v', '.ogv', '.ts',
  '.mp3', '.wav', '.flac', '.aac', '.ogg', '.m4a', '.wma', '.opus', '.weba',
  // Documents
  '.pdf', '.epub', '.mobi', '.docx', '.xlsx', '.pptx',
  // Images / Disk
  '.img', '.vhd', '.vmdk', '.torrent'
];

const CATCH_MIMES = [
  'application/zip',
  'application/x-zip-compressed',
  'application/x-rar-compressed',
  'application/x-7z-compressed',
  'application/x-tar',
  'application/x-gzip',
  'application/x-msdownload',
  'application/vnd.android.package-archive',
  'application/octet-stream',
  'application/pdf',
  'video/mp4',
  'video/x-matroska',
  'video/webm',
  'video/quicktime',
  'video/x-msvideo',
  'audio/mpeg',
  'audio/mp3',
  'audio/mp4',
  'audio/x-m4a',
  'audio/aac',
  'audio/ogg',
  'audio/opus',
  'audio/webm',
  'audio/x-wav',
  'audio/wav',
  'audio/flac'
];

let captureDownloadsEnabled = true;
let handledBrowserDownloads = new Set();
const inFlightDownloadKeys = new Set();

function storageGet(keys) {
  return new Promise((resolve) => {
    try {
      chrome.storage.local.get(keys, (res) => {
        void chrome.runtime.lastError;
        resolve(res || {});
      });
    } catch (_) {
      resolve({});
    }
  });
}

function getDownloadUniqueKey(item) {
  return `${item.id}|${item.startTime || ''}`;
}

function markDownloadHandled(item) {
  try {
    const key = getDownloadUniqueKey(item);
    handledBrowserDownloads.add(key);
    const arr = Array.from(handledBrowserDownloads).slice(-100);
    handledBrowserDownloads = new Set(arr);
    chrome.storage.local.set({ handledBrowserDownloads: arr }, () => { void chrome.runtime.lastError; });
  } catch (_) {}
}

function seedExistingBrowserDownloads() {
  if (!chrome.downloads || !chrome.downloads.search) return;
  try {
    chrome.downloads.search({}, async (items) => {
      void chrome.runtime.lastError;
      if (!Array.isArray(items) || items.length === 0) return;
      const stored = await storageGet({ handledBrowserDownloads: [] });
      if (Array.isArray(stored.handledBrowserDownloads)) {
        stored.handledBrowserDownloads.forEach(k => handledBrowserDownloads.add(k));
      }
      for (const it of items) {
        handledBrowserDownloads.add(getDownloadUniqueKey(it));
      }
      const trimmed = Array.from(handledBrowserDownloads).slice(-100);
      handledBrowserDownloads = new Set(trimmed);
      chrome.storage.local.set({ handledBrowserDownloads: trimmed }, () => { void chrome.runtime.lastError; });
    });
  } catch (_) {}
}

chrome.storage.local.get({ captureDownloads: true, handledBrowserDownloads: [] }, (res) => {
  if (res) {
    captureDownloadsEnabled = res.captureDownloads !== false;
    if (Array.isArray(res.handledBrowserDownloads)) {
      handledBrowserDownloads = new Set(res.handledBrowserDownloads);
    }
  }
});
chrome.storage.onChanged.addListener((changes, area) => {
  if (area === 'local' && changes.captureDownloads) {
    captureDownloadsEnabled = changes.captureDownloads.newValue !== false;
  }
});

function isLiveNewBrowserDownload(item) {
  if (!item || !captureDownloadsEnabled) return false;
  if (item.byExtensionId && item.byExtensionId === chrome.runtime.id) return false;
  if (item.state && item.state !== 'in_progress') return false;
  if (item.paused) return false;
  if (item.startTime) {
    const startedAt = Date.parse(item.startTime);
    if (!isNaN(startedAt) && (Date.now() - startedAt) > 15000) {
      return false;
    }
  }
  return true;
}

async function isCaptureAndUnhandled(item) {
  if (!isLiveNewBrowserDownload(item)) return false;
  const key = getDownloadUniqueKey(item);
  if (inFlightDownloadKeys.has(key) || handledBrowserDownloads.has(key)) return false;
  inFlightDownloadKeys.add(key);

  const res = await storageGet({ captureDownloads: true, handledBrowserDownloads: [] });
  captureDownloadsEnabled = res.captureDownloads !== false;
  if (!captureDownloadsEnabled) {
    inFlightDownloadKeys.delete(key);
    return false;
  }
  if (Array.isArray(res.handledBrowserDownloads)) {
    res.handledBrowserDownloads.forEach(k => handledBrowserDownloads.add(k));
  }
  if (handledBrowserDownloads.has(key)) return false;
  return true;
}

function sendTabMessageSafe(tabId, msg) {
  if (typeof tabId !== 'number' || tabId < 0) return;
  try {
    if (typeof browser !== 'undefined' && browser.tabs && typeof browser.tabs.sendMessage === 'function') {
      browser.tabs.sendMessage(tabId, msg).catch(() => {});
    } else {
      chrome.tabs.sendMessage(tabId, msg, () => {
        void chrome.runtime.lastError;
      });
    }
  } catch (_) {}
}

function cookiesGetAll(query) {
  try {
    if (typeof browser !== 'undefined' && browser.cookies && typeof browser.cookies.getAll === 'function') {
      return browser.cookies.getAll(query);
    }
    return new Promise((resolve) => {
      chrome.cookies.getAll(query, (cookies) => {
        void chrome.runtime.lastError;
        resolve(Array.isArray(cookies) ? cookies : []);
      });
    });
  } catch (_) {
    return Promise.resolve([]);
  }
}

async function getCookiesForUrl(targetUrl) {
  if (!targetUrl || targetUrl.startsWith('blob:') || targetUrl.startsWith('data:') || targetUrl.startsWith('filesystem:')) return '';
  try {
    const cookies = await cookiesGetAll({ url: targetUrl });
    const cookieMap = new Map();
    if (Array.isArray(cookies)) {
      cookies.forEach(c => cookieMap.set(c.name, c.value));
    }

    // Extract base domain and fetch domain-level cookies (GitHub, SourceForge, MediaFire, etc.)
    try {
      const u = new URL(targetUrl);
      const hostParts = u.hostname.split('.');
      if (hostParts.length >= 2) {
        const rootDomain = '.' + hostParts.slice(-2).join('.');
        const domainCookies = await cookiesGetAll({ domain: rootDomain });
        if (Array.isArray(domainCookies)) {
          domainCookies.forEach(c => {
            if (!cookieMap.has(c.name)) cookieMap.set(c.name, c.value);
          });
        }
        const bareDomainCookies = await cookiesGetAll({ domain: hostParts.slice(-2).join('.') });
        if (Array.isArray(bareDomainCookies)) {
          bareDomainCookies.forEach(c => {
            if (!cookieMap.has(c.name)) cookieMap.set(c.name, c.value);
          });
        }
      }
    } catch (_) {}

    const pairs = [];
    cookieMap.forEach((v, k) => pairs.push(`${k}=${v}`));
    return pairs.join('; ');
  } catch (err) {
    console.warn('[Tafim] Failed to get cookies:', err);
    return '';
  }
}

// Context Menu: "Download with Tafim"
function ensureContextMenu() {
  try {
    chrome.contextMenus.removeAll(() => {
      void chrome.runtime.lastError;
      chrome.contextMenus.create({
        id: 'tafim-download-link',
        title: 'Download with Tafim',
        contexts: ['link', 'image', 'video', 'audio']
      }, () => {
        void chrome.runtime.lastError;
      });
    });
  } catch (_) {}
}

chrome.runtime.onInstalled.addListener(() => {
  ensureContextMenu();
  seedExistingBrowserDownloads();
});
if (chrome.runtime.onStartup) {
  chrome.runtime.onStartup.addListener(() => {
    ensureContextMenu();
    seedExistingBrowserDownloads();
  });
}
ensureContextMenu();
seedExistingBrowserDownloads();

chrome.contextMenus.onClicked.addListener(async (info, tab) => {
  const url = info.linkUrl || info.srcUrl;
  if (url) {
    if (url.startsWith('blob:') || url.startsWith('data:') || url.startsWith('filesystem:')) return;
    const cookies = await getCookiesForUrl(url);
    sendDownloadToTafim(url, '', info.pageUrl || (tab && tab.url) || '', navigator.userAgent, cookies);
  }
});

function getBaseFilename(filePath) {
  if (!filePath) return '';
  const parts = String(filePath).split(/[\\/]/);
  return parts[parts.length - 1] || '';
}

function shouldInterceptDownload(rawUrl, filename, mime) {
  const fnLower = (filename || '').toLowerCase();
  const urlLower = (rawUrl || '').toLowerCase();
  const mimeLower = (mime || '').toLowerCase();

  const extMatch = CATCH_EXTENSIONS.some(ext =>
    fnLower.endsWith(ext) ||
    urlLower.endsWith(ext) ||
    urlLower.includes(ext + '?') ||
    urlLower.includes(ext + '&')
  );

  const mimeMatch = CATCH_MIMES.some(m => mimeLower.includes(m));
  const isCloudDownload = rawUrl.includes('drive.google.com') ||
    rawUrl.includes('drive.usercontent.google.com') ||
    rawUrl.includes('docs.google.com') ||
    rawUrl.includes('video-downloads.googleusercontent.com') ||
    rawUrl.includes('takeout.google.com') ||
    rawUrl.includes('takeout-download.usercontent.google.com') ||
    rawUrl.includes('dropbox.com') ||
    rawUrl.includes('mediafire.com') ||
    rawUrl.includes('oaiusercontent.com');

  return extMatch || mimeMatch || isCloudDownload;
}

function cancelAndEraseDownload(id) {
  try {
    chrome.downloads.cancel(id, () => {
      void chrome.runtime.lastError;
      chrome.downloads.erase({ id }, () => {
        void chrome.runtime.lastError;
      });
    });
  } catch (_) {}
}

// Guarded Chromium-only API (not present in Firefox)
if (chrome.downloads && chrome.downloads.onDeterminingFilename) {
  chrome.downloads.onDeterminingFilename.addListener((item, suggest) => {
    if (!isLiveNewBrowserDownload(item)) {
      suggest();
      return;
    }

    const rawUrl = item.finalUrl || item.url || '';
    if (!rawUrl || rawUrl.startsWith('blob:') || rawUrl.startsWith('data:') || rawUrl.startsWith('filesystem:')) {
      suggest();
      return;
    }

    if (shouldInterceptDownload(rawUrl, item.filename, item.mime)) {
      (async () => {
        if (!(await isCaptureAndUnhandled(item))) {
          suggest();
          return;
        }
        markDownloadHandled(item);
        console.log('[Tafim] Intercepting download:', item.filename, rawUrl);

        let cookies = '';
        try {
          cookies = await getCookiesForUrl(rawUrl);
        } catch (_) {}

        const success = await sendDownloadToTafim(rawUrl, getBaseFilename(item.filename), item.referrer || '', navigator.userAgent, cookies);
        if (success) {
          cancelAndEraseDownload(item.id);
        } else {
          suggest();
        }
      })();
      return true;
    }

    suggest();
  });
}

// Primary Download Sniffer in Firefox: onCreated (handles extension, MIME, filename, and cloud downloads)
if (chrome.downloads && chrome.downloads.onCreated) {
  chrome.downloads.onCreated.addListener(async (item) => {
    if (!isLiveNewBrowserDownload(item)) return;

    const rawUrl = item.finalUrl || item.url || '';
    if (!rawUrl || rawUrl.startsWith('blob:') || rawUrl.startsWith('data:') || rawUrl.startsWith('filesystem:')) return;

    if (shouldInterceptDownload(rawUrl, item.filename, item.mime)) {
      if (!(await isCaptureAndUnhandled(item))) return;
      markDownloadHandled(item);
      console.log('[Tafim] Intercepting Firefox download:', item.filename, rawUrl);
      let cookies = '';
      try {
        cookies = await getCookiesForUrl(rawUrl);
      } catch (_) {}

      const baseName = getBaseFilename(item.filename);
      const success = await sendDownloadToTafim(rawUrl, baseName, item.referrer || '', navigator.userAgent, cookies);
      if (success) {
        cancelAndEraseDownload(item.id);
      }
    }
  });
}

const recentDispatchedUrls = new Map();

function sendDownloadToTafim(url, filename, pageUrl, userAgent, cookies, audioUrl, isDash, qualityHeight, audioOnly, audioFormat, audioBitrate) {
  if (!url) return Promise.resolve(false);

  const isAudioOnly = !!audioOnly;
  const dedupeKey = `${url}|${isAudioOnly ? 'audio:' + (audioFormat || 'mp3') + ':' + (audioBitrate || '320') : 'video:' + (qualityHeight || 0)}`;
  const now = Date.now();
  if (recentDispatchedUrls.has(dedupeKey)) {
    if (now - recentDispatchedUrls.get(dedupeKey) < 4000) {
      console.log('[Tafim] Debouncing duplicate download dispatch for:', dedupeKey);
      return Promise.resolve(true);
    }
  }
  recentDispatchedUrls.set(dedupeKey, now);
  if (recentDispatchedUrls.size > 100) {
    for (const [u, t] of recentDispatchedUrls.entries()) {
      if (now - t > 30000) recentDispatchedUrls.delete(u);
    }
  }

  console.log('[Tafim] Sending to Tafim:', url, 'audio:', audioUrl, 'audioOnly:', isAudioOnly, audioFormat, filename);

  const payload = {
    url: url,
    audioUrl: audioUrl || '',
    isDash: !isAudioOnly && (!!isDash || !!audioUrl),
    filename: filename,
    pageUrl: pageUrl,
    userAgent: userAgent || navigator.userAgent,
    cookies: cookies || '',
    qualityHeight: isAudioOnly ? 0 : (qualityHeight || 0),
    audioOnly: isAudioOnly,
    audioFormat: audioFormat || 'mp3',
    audioBitrate: audioBitrate || '320'
  };

  // 1. Send to local HTTP API (immediate dispatch to active Tafim.exe)
  return sendHttpToTafim(payload).then(httpSuccess => {
    if (httpSuccess) return true;

    // 2. Fallback: Native Messaging Host (launches Tafim.exe if not running)
    return new Promise((resolve) => {
      try {
        chrome.runtime.sendNativeMessage('com.tafim.downloader', payload, (response) => {
          if (chrome.runtime.lastError || !response || !response.success) {
            resolve(false);
          } else {
            resolve(true);
          }
        });
      } catch (_) {
        resolve(false);
      }
    });
  });
}

function sendHttpToTafim(payload) {
  return fetch(TAFIM_API, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(payload)
  })
    .then(res => res.json())
    .then(data => {
      console.log('[Tafim] HTTP API success:', data);
      return data.success === true;
    })
    .catch(err => {
      console.warn('[Tafim] HTTP API failed. Is Tafim running?', err);
      return false;
    });
}

// Media Sniffing Engine for Streaming Video & Audio (DASH support for YouTube, Facebook, etc.)
const capturedMediaByTab = new Map(); // tabId -> Map(url -> mediaItem)
const capturedAudioByTab = new Map(); // tabId -> { url, itag, mime, timestamp }
const capturedAudioListByTab = new Map(); // tabId -> Map(key -> audioItem)

function cleanStreamUrl(rawUrl) {
  try {
    const u = new URL(rawUrl);
    [
      'range', 'bytestart', 'byteend', 'ump', 'rn', 'rbuf', 'sq',
      'alr', 'srfvp', 'begin', 'len', 'cmo'
    ].forEach((key) => u.searchParams.delete(key));
    return u.toString();
  } catch (_) {
    return rawUrl;
  }
}

const ITAG_MAP = {
  '18': { container: 'MP4 file', quality: 'quality 360p', height: 360, isDash: false },
  '22': { container: 'MP4 file', quality: 'quality 720p HD', height: 720, isDash: false },
  '137': { container: 'MP4 file', quality: 'quality 1080p', height: 1080, isDash: true },
  '299': { container: 'MP4 file', quality: 'quality 1080p60', height: 1080, isDash: true },
  '248': { container: 'WebM file', quality: 'quality 1080p', height: 1080, isDash: true },
  '303': { container: 'WebM file', quality: 'quality 1080p60', height: 1080, isDash: true },
  '136': { container: 'MP4 file', quality: 'quality 720p', height: 720, isDash: true },
  '298': { container: 'MP4 file', quality: 'quality 720p60', height: 720, isDash: true },
  '247': { container: 'WebM file', quality: 'quality 720p', height: 720, isDash: true },
  '302': { container: 'WebM file', quality: 'quality 720p60', height: 720, isDash: true },
  '135': { container: 'MP4 file', quality: 'quality 480p', height: 480, isDash: true },
  '244': { container: 'WebM file', quality: 'quality 480p', height: 480, isDash: true },
  '134': { container: 'MP4 file', quality: 'quality 360p', height: 360, isDash: true },
  '243': { container: 'WebM file', quality: 'quality 360p', height: 360, isDash: true },
  '133': { container: 'MP4 file', quality: 'quality 240p', height: 240, isDash: true },
  '242': { container: 'WebM file', quality: 'quality 240p', height: 240, isDash: true },
  '160': { container: 'MP4 file', quality: 'quality 144p', height: 144, isDash: true },
  '278': { container: 'WebM file', quality: 'quality 144p', height: 144, isDash: true },
  '139': { container: 'M4A Audio file', quality: 'quality 48k', isAudio: true },
  '140': { container: 'M4A Audio file', quality: 'quality 128k', isAudio: true },
  '141': { container: 'M4A Audio file', quality: 'quality 256k', isAudio: true },
  '258': { container: 'M4A Audio file', quality: 'quality 384k', isAudio: true },
  '251': { container: 'WebM Audio file', quality: 'quality 160k', isAudio: true },
  '250': { container: 'WebM Audio file', quality: 'quality 70k', isAudio: true },
  '249': { container: 'WebM Audio file', quality: 'quality 50k', isAudio: true },
  '313': { container: 'WebM file', quality: 'quality 2160p 4K', height: 2160, isDash: true },
  '315': { container: 'WebM file', quality: 'quality 2160p60 4K', height: 2160, isDash: true },
  '271': { container: 'WebM file', quality: 'quality 1440p 2K', height: 1440, isDash: true },
  '308': { container: 'WebM file', quality: 'quality 1440p60 2K', height: 1440, isDash: true },
  '401': { container: 'MP4 file', quality: 'quality 2160p 4K', height: 2160, isDash: true },
  '400': { container: 'MP4 file', quality: 'quality 1440p 2K', height: 1440, isDash: true },
  '399': { container: 'MP4 file', quality: 'quality 1080p', height: 1080, isDash: true },
  '398': { container: 'MP4 file', quality: 'quality 720p', height: 720, isDash: true },
  '397': { container: 'MP4 file', quality: 'quality 480p', height: 480, isDash: true },
  '396': { container: 'MP4 file', quality: 'quality 360p', height: 360, isDash: true }
};

chrome.webRequest.onResponseStarted.addListener((details) => {
  if (details.tabId < 0) return;
  const url = details.url;

  let isVideo = false;
  let isAudio = false;
  let isDash = false;
  let container = 'MP4 file';
  let quality = '';
  let mime = 'video/mp4';
  let sizeStr = '';
  let bytes = 0;
  let itag = null;
  let height = 0;
  let fbAssetId = '';

  // 1. YouTube googlevideo.com
  if (url.includes('googlevideo.com/videoplayback')) {
    try {
      const u = new URL(url);
      itag = u.searchParams.get('itag');
      const clen = u.searchParams.get('clen');
      if (clen) {
        bytes = parseInt(clen, 10);
        if (!isNaN(bytes) && bytes > 0) {
          sizeStr = (bytes / (1024 * 1024)).toFixed(1) + ' MB';
        }
      }

      if (url.includes('mime=audio') || (itag && ITAG_MAP[itag] && ITAG_MAP[itag].isAudio) || itag === '171') {
        isAudio = true;
        mime = url.includes('mime=audio%2Fwebm') ? 'audio/webm' : 'audio/mp4';
      } else if (url.includes('mime=video') || (itag && ITAG_MAP[itag] && !ITAG_MAP[itag].isAudio) || itag) {
        isVideo = true;
        if (itag && ITAG_MAP[itag]) {
          container = ITAG_MAP[itag].container;
          quality = ITAG_MAP[itag].quality;
          isDash = ITAG_MAP[itag].isDash;
          height = ITAG_MAP[itag].height || 0;
        } else {
          isDash = true;
          quality = itag ? ('itag ' + itag) : '';
        }
      }
    } catch (_) {}
  }
  // 2. Facebook fbcdn.net
  else if (url.includes('fbcdn.net')) {
    let ct = '';
    if (details.responseHeaders) {
      for (const h of details.responseHeaders) {
        const hName = h.name.toLowerCase();
        if (hName === 'content-type') {
          ct = h.value.toLowerCase();
        } else if (hName === 'content-length' && bytes === 0) {
          const cl = parseInt(h.value, 10);
          if (!isNaN(cl) && cl > 0) {
            bytes = cl;
            sizeStr = (bytes / (1024 * 1024)).toFixed(1) + ' MB';
          }
        }
      }
    }

    const uLower = url.toLowerCase();
    const isNonMedia = ct.startsWith('image/') || ct.startsWith('text/') ||
      ct.includes('javascript') || ct.includes('json') || ct.includes('font/') ||
      uLower.includes('.jpg') || uLower.includes('.jpeg') || uLower.includes('.png') ||
      uLower.includes('.webp') || uLower.includes('.gif') || uLower.includes('.css') || uLower.includes('.js');

    if (!isNonMedia) {
      let efgDecoded = '';
      let efgObj = null;
      try {
        const u = new URL(url);
        const efg = u.searchParams.get('efg');
        if (efg) {
          efgDecoded = atob(efg.replace(/-/g, '+').replace(/_/g, '/'));
          try { efgObj = JSON.parse(efgDecoded); } catch (_) {}
        }
      } catch (_) {}

      const efgTag = String(
        (efgObj && (efgObj.vencode_tag || efgObj.encode_tag)) || efgDecoded || ''
      ).toLowerCase();
      if (efgObj) {
        fbAssetId = String(efgObj.xpv_asset_id || efgObj.asset_id || efgObj.video_id || '');
      }

      const efgMime = String((efgObj && efgObj.mime_type) || '').toLowerCase();
      const efgIsAudio = (efgTag.includes('audio') && !efgTag.includes('h264') && !efgTag.includes('avc') &&
        !efgTag.includes('vp9') && !efgTag.includes('av1') && !efgTag.includes('hevc')) ||
        efgMime.startsWith('audio/');
      const resMatch = efgTag.match(/(\d{3,4})\s*p/);
      if (resMatch) {
        height = parseInt(resMatch[1], 10);
      }

      if (ct.startsWith('audio/') || uLower.includes('mime=audio') || uLower.includes('/audio/') || efgIsAudio) {
        isAudio = true;
        mime = ct.startsWith('audio/') ? ct : (efgMime || 'audio/mp4');
      } else if (ct.startsWith('video/') || uLower.includes('.mp4') || uLower.includes('bytestart=')) {
        isVideo = true;
        isDash = !efgTag.includes('progressive');
        container = ct.includes('webm') ? 'WebM file' : 'MP4 file';
        quality = height > 0 ? (height >= 720 ? `quality ${height}p HD` : `quality ${height}p`) : 'quality HD';
        mime = ct || 'video/mp4';
      }
    }
  }
  // 3. Generic video/audio content types
  else if (details.responseHeaders) {
    for (const h of details.responseHeaders) {
      const hName = h.name.toLowerCase();
      if (hName === 'content-length' && bytes === 0) {
        const cl = parseInt(h.value, 10);
        if (!isNaN(cl) && cl > 0) {
          bytes = cl;
          sizeStr = (bytes / (1024 * 1024)).toFixed(1) + ' MB';
        }
      }
      if (hName === 'content-type') {
        const ct = h.value.toLowerCase();
        if (ct.startsWith('video/') || ct.includes('application/dash+xml')) {
          isVideo = true;
          isDash = true;
          mime = ct;
          container = ct.includes('webm') ? 'WebM file' : 'MP4 file';
          quality = 'quality Video Stream';
        } else if (ct.startsWith('audio/')) {
          isAudio = true;
          mime = ct;
        }
      }
    }
  }

  // Handle Audio Stream discovery
  if (isAudio) {
    const minAudioBytes = url.includes('fbcdn.net') ? 4 * 1024 : 12 * 1024;
    if (bytes > 0 && bytes < minAudioBytes) {
      return;
    }

    const streamUrl = cleanStreamUrl(url);
    let audioContainer = 'M4A Audio';
    let audioQuality = 'Audio Stream';
    let audioExt = 'm4a';

    if (itag && ITAG_MAP[itag] && ITAG_MAP[itag].isAudio) {
      audioContainer = ITAG_MAP[itag].container.replace(' file', '');
      audioQuality = ITAG_MAP[itag].quality;
      audioExt = audioContainer.includes('WebM') ? 'opus' : 'm4a';
    } else {
      const mLower = (mime || '').toLowerCase();
      const uLower = streamUrl.toLowerCase();
      if (mLower.includes('mpeg') || mLower.includes('mp3') || uLower.includes('.mp3')) {
        audioContainer = 'MP3 Audio';
        audioQuality = 'MP3';
        audioExt = 'mp3';
      } else if (mLower.includes('webm') || mLower.includes('opus') || uLower.includes('.opus')) {
        audioContainer = 'WebM Audio';
        audioQuality = 'Opus';
        audioExt = 'opus';
      } else if (mLower.includes('ogg') || uLower.includes('.ogg')) {
        audioContainer = 'OGG Audio';
        audioQuality = 'Vorbis';
        audioExt = 'ogg';
      } else if (mLower.includes('wav') || uLower.includes('.wav')) {
        audioContainer = 'WAV Audio';
        audioQuality = 'Lossless';
        audioExt = 'wav';
      } else if (mLower.includes('flac') || uLower.includes('.flac')) {
        audioContainer = 'FLAC Audio';
        audioQuality = 'Lossless';
        audioExt = 'flac';
      } else if (mLower.includes('aac') || uLower.includes('.aac')) {
        audioContainer = 'AAC Audio';
        audioQuality = 'AAC';
        audioExt = 'aac';
      } else {
        audioContainer = 'M4A Audio';
        audioQuality = 'AAC';
        audioExt = 'm4a';
      }
    }

    capturedAudioByTab.set(details.tabId, {
      url: streamUrl,
      itag: itag,
      mime: mime,
      assetId: fbAssetId,
      sizeStr: sizeStr,
      bytes: bytes,
      container: audioContainer,
      quality: audioQuality,
      ext: audioExt,
      timestamp: Date.now()
    });

    if (!capturedAudioListByTab.has(details.tabId)) {
      capturedAudioListByTab.set(details.tabId, new Map());
    }
    const tabAudios = capturedAudioListByTab.get(details.tabId);
    const audioKey = itag ? ('itag:' + itag) : (audioContainer + '|' + streamUrl.split('?')[0]);
    const audioItem = {
      url: streamUrl,
      isAudio: true,
      itag: itag,
      assetId: fbAssetId,
      type: mime,
      container: audioContainer,
      quality: audioQuality,
      ext: audioExt,
      sizeStr: sizeStr,
      bytes: bytes,
      timestamp: Date.now()
    };
    const prevAudio = tabAudios.get(audioKey);
    if (!prevAudio || bytes > (prevAudio.bytes || 0)) {
      tabAudios.set(audioKey, audioItem);
    }

    // Retroactively update matching DASH videos on this tab with the newly discovered audio stream
    if (capturedMediaByTab.has(details.tabId)) {
      const tabMedia = capturedMediaByTab.get(details.tabId);
      for (const mediaItem of tabMedia.values()) {
        if (!mediaItem.isDash) continue;
        if (fbAssetId && mediaItem.assetId) {
          if (fbAssetId === mediaItem.assetId) {
            mediaItem.audioUrl = streamUrl;
          }
        } else if (!mediaItem.audioUrl) {
          mediaItem.audioUrl = streamUrl;
        }
      }
    }

    sendTabMessageSafe(details.tabId, {
      action: 'tafimAudioDiscovered',
      audioUrl: streamUrl,
      itag: itag,
      audioItem: audioItem
    });
  }

  // Handle Video Stream discovery
  if (isVideo) {
    // Skip tiny UMP/init packets unless clen says the real file is larger
    if (bytes > 0 && bytes < 80 * 1024) {
      return;
    }
    if (!quality) {
      return;
    }

    const streamUrl = cleanStreamUrl(url);
    if (!capturedMediaByTab.has(details.tabId)) {
      capturedMediaByTab.set(details.tabId, new Map());
    }
    const tabMedia = capturedMediaByTab.get(details.tabId);

    let audioUrl = '';
    if (isDash) {
      if (fbAssetId && capturedAudioListByTab.has(details.tabId)) {
        for (const a of capturedAudioListByTab.get(details.tabId).values()) {
          if (a.assetId && a.assetId === fbAssetId) {
            audioUrl = a.url;
            break;
          }
        }
      }
      if (!audioUrl && !fbAssetId && capturedAudioByTab.has(details.tabId)) {
        audioUrl = capturedAudioByTab.get(details.tabId).url;
      }
    }

    const mediaKey = fbAssetId
      ? ('fb:' + fbAssetId + ':' + (height > 0 ? height : streamUrl.split('?')[0]))
      : ((height > 0) ? ('h:' + height) : (itag ? ('itag:' + itag) : ('url:' + streamUrl.split('?')[0])));
    if (!tabMedia.has(mediaKey)) {
      const mediaItem = {
        url: streamUrl,
        audioUrl: audioUrl,
        isDash: isDash,
        assetId: fbAssetId,
        type: mime,
        container: container,
        quality: quality,
        sizeStr: sizeStr,
        bytes: bytes,
        itag: itag,
        height: height,
        timestamp: Date.now()
      };
      tabMedia.set(mediaKey, mediaItem);
      sendTabMessageSafe(details.tabId, {
        action: 'tafimMediaDiscovered',
        media: mediaItem
      });
    } else {
      const existing = tabMedia.get(mediaKey);
      if (audioUrl && !existing.audioUrl) {
        existing.audioUrl = audioUrl;
      }
      if (bytes > (existing.bytes || 0)) {
        existing.bytes = bytes;
        existing.sizeStr = sizeStr;
        existing.url = streamUrl;
      }
    }
  }
}, { urls: ["<all_urls>"] }, ["responseHeaders"]);

chrome.tabs.onRemoved.addListener((tabId) => {
  capturedMediaByTab.delete(tabId);
  capturedAudioByTab.delete(tabId);
  capturedAudioListByTab.delete(tabId);
});

chrome.tabs.onUpdated.addListener((tabId, changeInfo) => {
  if (changeInfo.url) {
    capturedMediaByTab.delete(tabId);
    capturedAudioByTab.delete(tabId);
    capturedAudioListByTab.delete(tabId);
    sendTabMessageSafe(tabId, {
      action: 'tafimTabNavigated',
      url: changeInfo.url
    });
  }
});

chrome.runtime.onMessage.addListener((msg, sender, sendResponse) => {
  if (msg.action === 'getCapturedMedia') {
    const targetTabId = msg.tabId || (sender.tab && sender.tab.id);
    const tabMedia = targetTabId ? capturedMediaByTab.get(targetTabId) : null;
    const list = tabMedia ? Array.from(tabMedia.values()) : [];
    const curAudio = targetTabId ? capturedAudioByTab.get(targetTabId) : null;
    const tabAudios = targetTabId ? capturedAudioListByTab.get(targetTabId) : null;
    const audioItems = tabAudios ? Array.from(tabAudios.values()) : [];
    sendResponse({ media: list, audio: curAudio ? curAudio.url : '', audioItems: audioItems });
    return true;
  }
  if (msg.action === 'triggerDownload') {
    (async () => {
      let browserCookies = '';
      if (msg.url) {
        try {
          browserCookies = await getCookiesForUrl(msg.url);
        } catch (_) {}
      }
      const cookieMap = new Map();
      const addCookies = (raw) => {
        if (!raw) return;
        for (const pair of raw.split(';')) {
          const idx = pair.indexOf('=');
          if (idx > 0) {
            const k = pair.slice(0, idx).trim();
            const v = pair.slice(idx + 1).trim();
            if (k) cookieMap.set(k, v);
          }
        }
      };
      addCookies(msg.cookies || '');
      addCookies(browserCookies);
      const cookies = Array.from(cookieMap.entries()).map(([k, v]) => `${k}=${v}`).join('; ');

      const ok = await sendDownloadToTafim(
        msg.url, msg.filename, msg.pageUrl || (sender.tab && sender.tab.url) || '',
        msg.userAgent || navigator.userAgent, cookies,
        msg.audioUrl, msg.isDash, msg.qualityHeight,
        msg.audioOnly, msg.audioFormat, msg.audioBitrate
      );
      sendResponse({ success: ok });
    })();
    return true;
  }
});
