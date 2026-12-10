// Tafim Video Sniffer & Link Click Interceptor (Firefox Edition)
// Classic IDM-Style Floating Bar & Resolution Dropdown with CSP-Safe Bridge + wrappedJSObject Fallback

(function () {
  'use strict';

  const trackedVideos = new WeakSet();
  let ytBridgeFormats = [];
  let ytBridgeQualityLevels = [];
  let showPanelEnabled = true;
  let ytBridgeInjected = false;
  let fbBridgeInjected = false;

  if (typeof chrome !== 'undefined' && chrome.storage && chrome.storage.local) {
    chrome.storage.local.get({ showVideoPanel: true }, (res) => {
      if (res) showPanelEnabled = res.showVideoPanel !== false;
    });
    chrome.storage.onChanged.addListener((changes, area) => {
      if (area === 'local' && changes.showVideoPanel) {
        showPanelEnabled = changes.showVideoPanel.newValue !== false;
      }
    });
  }

  function isYouTubePage() {
    const h = window.location.hostname.toLowerCase();
    return h.includes('youtube.com') || h.includes('youtu.be');
  }

  function isFacebookPage() {
    const h = window.location.hostname.toLowerCase();
    return h.includes('facebook.com') || h.includes('fb.watch') || h.includes('fb.com');
  }

  function injectPageScript(scriptName) {
    try {
      if (typeof chrome === 'undefined' || !chrome.runtime || typeof chrome.runtime.getURL !== 'function') return;
      const root = document.head || document.documentElement;
      if (!root) return;
      const script = document.createElement('script');
      script.src = chrome.runtime.getURL(scriptName);
      script.async = false;
      script.onload = () => { script.remove(); };
      script.onerror = () => { script.remove(); };
      root.appendChild(script);
    } catch (_) {}
  }

  function ensureSiteBridges() {
    if (isYouTubePage() && !ytBridgeInjected) {
      ytBridgeInjected = true;
      injectPageScript('yt_bridge.js');
    }
    if (isFacebookPage() && !fbBridgeInjected) {
      fbBridgeInjected = true;
      injectPageScript('fb_bridge.js');
    }
  }

  ensureSiteBridges();

  const DOWNLOADABLE_EXTS = [
    '.zip', '.rar', '.7z', '.tar', '.gz', '.bz2', '.iso', '.dmg',
    '.exe', '.msi', '.apk', '.bin', '.deb', '.rpm',
    '.mp4', '.mkv', '.webm', '.avi', '.mov', '.flv', '.wmv',
    '.mp3', '.wav', '.flac', '.aac', '.ogg', '.m4a', '.opus', '.wma',
    '.pdf', '.epub', '.docx', '.xlsx', '.pptx', '.torrent'
  ];

  // 1. Intercept direct file links
  document.addEventListener('click', (e) => {
    let target = e.target;
    while (target && target.tagName !== 'A') {
      target = target.parentElement;
    }

    if (!target || !target.href) return;

    const href = target.href.trim();
    if (href.startsWith('javascript:') || href.startsWith('#') || href.startsWith('blob:') || href.startsWith('data:') || href.startsWith('filesystem:')) return;
    if (!href.startsWith('http://') && !href.startsWith('https://')) return;

    const hrefLower = href.toLowerCase();

    const matchesExt = DOWNLOADABLE_EXTS.some(ext =>
      hrefLower.endsWith(ext) ||
      hrefLower.includes(ext + '?') ||
      hrefLower.includes(ext + '&')
    );

    // Only intercept direct file-extension links on DOM click; let browser follow
    // <a download> redirect/token gates (/go/..., Drive/CDN wrappers) so
    // background.js captures the final resolved CDN URL with full cookies.
    if (matchesExt) {
      e.preventDefault();
      e.stopPropagation();

      let filename = target.getAttribute('download') || '';
      if (!filename) {
        try {
          const u = new URL(href);
          const parts = u.pathname.split('/');
          filename = parts[parts.length - 1] || 'download';
        } catch (_) {
          filename = 'download';
        }
      }

      showToast('🚀 Intercepted! Sending to Tafim...', '#1e90ff');
      sendToTafim(href, filename);
    }
  }, true);

  // 2. Track media streams discovered for this tab by background.js
  const tabCapturedMedia = [];
  const tabCapturedAudioItems = [];
  let tabCapturedAudioUrl = '';
  const fbVideoCache = new WeakMap(); // HTMLMediaElement -> fb info
  const pendingFbReqs = new Map();
  let fbReqCounter = 0;

  if (typeof chrome !== 'undefined' && chrome.runtime && chrome.runtime.onMessage) {
    chrome.runtime.onMessage.addListener((msg) => {
      if (msg.action === 'tafimTabNavigated') {
        tabCapturedMedia.length = 0;
        tabCapturedAudioItems.length = 0;
        tabCapturedAudioUrl = '';
      }
      if (msg.action === 'tafimAudioDiscovered' && msg.audioUrl) {
        tabCapturedAudioUrl = msg.audioUrl;
        for (const m of tabCapturedMedia) {
          if (m.isDash && (!m.audioUrl || (msg.audioItem && msg.audioItem.assetId && m.assetId === msg.audioItem.assetId))) {
            m.audioUrl = msg.audioUrl;
          }
        }
        if (msg.audioItem && !tabCapturedAudioItems.some(a => a.url === msg.audioItem.url)) {
          tabCapturedAudioItems.unshift(msg.audioItem);
        }
      }
      if (msg.action === 'tafimMediaDiscovered' && msg.media) {
        if (msg.media.isDash && !msg.media.audioUrl) {
          const matchAudio = msg.media.assetId
            ? tabCapturedAudioItems.find(a => a.assetId === msg.media.assetId)
            : null;
          if (matchAudio) {
            msg.media.audioUrl = matchAudio.url;
          } else if (!msg.media.assetId && tabCapturedAudioUrl) {
            msg.media.audioUrl = tabCapturedAudioUrl;
          }
        }
        if (!tabCapturedMedia.some(m => m.url === msg.media.url || (m.height && m.height === msg.media.height && (!m.assetId || m.assetId === msg.media.assetId)))) {
          tabCapturedMedia.unshift(msg.media);
        }
      }
    });

    chrome.runtime.sendMessage({ action: 'getCapturedMedia' }, (resp) => {
      if (chrome.runtime.lastError || !resp) return;
      if (resp.audio) tabCapturedAudioUrl = resp.audio;
      if (Array.isArray(resp.audioItems)) {
        for (const a of resp.audioItems) {
          if (a && !tabCapturedAudioItems.some(x => x.url === a.url)) {
            tabCapturedAudioItems.push(a);
          }
        }
      }
      if (resp.media) {
        for (const m of resp.media) {
          if (m.isDash && !m.audioUrl) {
            const matchAudio = m.assetId
              ? tabCapturedAudioItems.find(a => a.assetId === m.assetId)
              : null;
            if (matchAudio) {
              m.audioUrl = matchAudio.url;
            } else if (!m.assetId && tabCapturedAudioUrl) {
              m.audioUrl = tabCapturedAudioUrl;
            }
          }
          if (!tabCapturedMedia.some(x => x.url === m.url || (x.height && x.height === m.height && (!x.assetId || x.assetId === m.assetId)))) {
            tabCapturedMedia.push(m);
          }
        }
      }
    });
  }

  window.addEventListener('message', (event) => {
    if (event.source !== window || !event.data) return;
    if (event.data.type === 'TAFIM_YT_PAGE_FORMATS') {
      if (Array.isArray(event.data.formats)) {
        ytBridgeFormats = event.data.formats;
      }
      if (Array.isArray(event.data.qualityLevels)) {
        ytBridgeQualityLevels = event.data.qualityLevels;
      }
    } else if (event.data.type === 'TAFIM_FB_VIDEO_DATA' && event.data.reqId) {
      const pending = pendingFbReqs.get(event.data.reqId);
      if (pending) {
        pendingFbReqs.delete(event.data.reqId);
        if (pending.video && event.data.info) {
          fbVideoCache.set(pending.video, event.data.info);
        }
        if (typeof pending.onDone === 'function') {
          pending.onDone(event.data.info || null);
        }
      }
    }
  });

  // Firefox wrappedJSObject fallback for YouTube when strict CSP blocks injected page scripts
  function readYtFormatsViaWrappedJS() {
    try {
      const w = window.wrappedJSObject;
      if (!w) return;

      let playerResp = null;
      const playerEl = document.getElementById('movie_player') || document.querySelector('.html5-video-player');
      const pWrap = playerEl && playerEl.wrappedJSObject ? playerEl.wrappedJSObject : null;
      if (pWrap && typeof pWrap.getPlayerResponse === 'function') {
        playerResp = pWrap.getPlayerResponse();
      }
      if (!playerResp && w.ytInitialPlayerResponse) {
        playerResp = w.ytInitialPlayerResponse;
      }
      if (!playerResp) {
        const flexy = document.querySelector('ytd-watch-flexy');
        if (flexy && flexy.wrappedJSObject && flexy.wrappedJSObject.playerData) {
          playerResp = flexy.wrappedJSObject.playerData;
        }
      }

      if (playerResp && playerResp.streamingData) {
        const sd = playerResp.streamingData;
        const formats = [];
        const addList = (arr) => {
          if (!arr) return;
          for (let i = 0; i < arr.length; i++) {
            const f = arr[i];
            if (!f || !f.itag) continue;
            const mime = String(f.mimeType || '');
            let h = Number(f.height) || 0;
            if (!h && f.qualityLabel) {
              const m = String(f.qualityLabel).match(/(\d{3,4})p/i);
              if (m) h = parseInt(m[1], 10);
            }
            formats.push({
              itag: f.itag,
              qualityLabel: String(f.qualityLabel || ''),
              quality: String(f.quality || ''),
              mimeType: mime,
              contentLength: f.contentLength || '',
              bitrate: Number(f.bitrate) || 0,
              approxDurationMs: Number(f.approxDurationMs) || 0,
              width: Number(f.width) || 0,
              height: h,
              fps: Number(f.fps) || 0,
              url: String(f.url || ''),
              isAudio: mime.toLowerCase().startsWith('audio/')
            });
          }
        };
        addList(sd.formats);
        addList(sd.adaptiveFormats);
        if (formats.length > 0) ytBridgeFormats = formats;
      }

      if (pWrap && typeof pWrap.getAvailableQualityLevels === 'function') {
        const ql = pWrap.getAvailableQualityLevels();
        if (ql && ql.length) {
          const copy = [];
          for (let i = 0; i < ql.length; i++) copy.push(String(ql[i]));
          ytBridgeQualityLevels = copy;
        }
      }
    } catch (_) {}
  }

  // Firefox wrappedJSObject fallback for Facebook React fiber & DASH manifests
  function parseDashManifestXmlLocal(xmlText) {
    const videos = [];
    let bestAudio = null;
    if (!xmlText || typeof xmlText !== 'string' || !xmlText.includes('<Representation')) {
      return { videos, audioUrl: '' };
    }
    try {
      const parser = new DOMParser();
      const doc = parser.parseFromString(xmlText, 'text/xml');
      const adaptationSets = doc.querySelectorAll('AdaptationSet');

      adaptationSets.forEach((as) => {
        const asMime = (as.getAttribute('mimeType') || '').toLowerCase();
        const asContent = (as.getAttribute('contentType') || '').toLowerCase();
        const reps = as.querySelectorAll('Representation');

        reps.forEach((rep) => {
          const repMime = (rep.getAttribute('mimeType') || asMime || '').toLowerCase();
          const baseEl = rep.querySelector('BaseURL');
          const baseUrl = baseEl ? (baseEl.textContent || '').trim() : '';
          if (!baseUrl || !baseUrl.startsWith('http')) return;

          const bandwidth = parseInt(rep.getAttribute('bandwidth') || '0', 10) || 0;
          const isAudio = repMime.startsWith('audio/') || asContent === 'audio' ||
            (rep.getAttribute('codecs') || '').toLowerCase().startsWith('mp4a');
          const isVideo = !isAudio && (repMime.startsWith('video/') || asContent === 'video' || rep.hasAttribute('height'));

          if (isAudio) {
            if (!bestAudio || bandwidth > bestAudio.bandwidth) {
              bestAudio = { url: baseUrl, bandwidth };
            }
          } else if (isVideo) {
            let height = parseInt(rep.getAttribute('height') || '0', 10) || 0;
            const fbQual = rep.getAttribute('FBQualityLabel') || '';
            if (!height && fbQual) {
              const m = fbQual.match(/(\d{3,4})\s*p/i);
              if (m) height = parseInt(m[1], 10);
            }
            const container = repMime.includes('webm') ? 'WebM file' : 'MP4 file';
            const quality = height > 0
              ? (height >= 720 ? `quality ${height}p HD` : `quality ${height}p`)
              : (fbQual ? `quality ${fbQual}` : 'quality HD');
            videos.push({ url: baseUrl, height, bandwidth, container, quality, isDash: true });
          }
        });
      });
    } catch (_) {}

    const audioUrl = bestAudio ? bestAudio.url : '';
    for (const v of videos) v.audioUrl = audioUrl;
    videos.sort((a, b) => (b.height - a.height) || (b.bandwidth - a.bandwidth));
    return { videos, audioUrl };
  }

  function scanFbWrappedObj(rootObj, result, seen, depth) {
    try {
      if (!rootObj || typeof rootObj !== 'object' || depth > 4 || seen.has(rootObj)) return;
      seen.add(rootObj);

      const checkUrl = (val) => (typeof val === 'string' && val.startsWith('http') ? val : '');

      if (!result.videoId) {
        const idCand = rootObj.videoID || rootObj.videoId || rootObj.fb_video_id || rootObj.media_id;
        if (typeof idCand === 'string' && /^\d{6,}$/.test(idCand)) {
          result.videoId = idCand;
        } else if (typeof idCand === 'number' && idCand > 100000) {
          result.videoId = String(idCand);
        }
      }

      if (!result.permalinkUrl) {
        const pCand = rootObj.permalink_url || rootObj.permalinkUrl || rootObj.shareable_url;
        if (typeof pCand === 'string' && (pCand.includes('/reel/') || pCand.includes('/videos/') || pCand.includes('/watch'))) {
          result.permalinkUrl = pCand;
        }
      }

      const hdCand = checkUrl(rootObj.playable_url_quality_hd || rootObj.browser_native_hd_url || rootObj.hd_src || rootObj.hd_src_no_ratelimit);
      if (hdCand && !result.hdUrl) result.hdUrl = hdCand;

      const sdCand = checkUrl(rootObj.playable_url || rootObj.browser_native_sd_url || rootObj.sd_src || rootObj.sd_src_no_ratelimit);
      if (sdCand && !result.sdUrl) result.sdUrl = sdCand;

      const dashCand = rootObj.dash_manifest || rootObj.dashManifest || rootObj.dash_manifest_xml || rootObj.video_dash_manifest;
      if (typeof dashCand === 'string' && dashCand.includes('<Representation') && !result.dashManifest) {
        result.dashManifest = dashCand;
      }

      if (depth >= 4) return;

      const priorityKeys = [
        'videoData', 'video', 'playbackData', 'playback', 'media', 'story', 'attachments',
        'playable_video', 'video_player', 'coreVideoPlayerProps', 'data', 'props',
        'browser_native_hd_url', 'browser_native_sd_url', 'playable_url', 'playable_url_quality_hd'
      ];
      for (const k of priorityKeys) {
        if (k in rootObj) {
          const val = rootObj[k];
          if (val && typeof val === 'object') {
            scanFbWrappedObj(val, result, seen, depth + 1);
          }
        }
      }

      if (depth <= 2) {
        let count = 0;
        for (const k of Object.keys(rootObj)) {
          if (count++ > 40) break;
          if (k === 'children' || k === 'owner' || k === '_owner' || k === 'return' || k === 'stateNode') continue;
          const val = rootObj[k];
          if (val && typeof val === 'object') {
            scanFbWrappedObj(val, result, seen, depth + 1);
          }
        }
      }
    } catch (_) {}
  }

  function extractFbInfoViaWrappedJS(videoEl) {
    const result = {
      videoId: '',
      permalinkUrl: '',
      hdUrl: '',
      sdUrl: '',
      dashManifest: '',
      dashVideos: [],
      dashAudioUrl: ''
    };
    try {
      const seen = new WeakSet();
      let domNode = videoEl;
      for (let step = 0; step < 16 && domNode; step++) {
        const wNode = domNode.wrappedJSObject || domNode;
        const keys = Object.keys(wNode);
        for (const key of keys) {
          if (key.startsWith('__reactProps$') || key.startsWith('__reactFiber$') || key.startsWith('__reactInternalInstance$')) {
            let fiber = wNode[key];
            if (key.startsWith('__reactProps$')) {
              scanFbWrappedObj(fiber, result, seen, 0);
            } else {
              for (let fStep = 0; fStep < 22 && fiber; fStep++) {
                if (fiber.memoizedProps) scanFbWrappedObj(fiber.memoizedProps, result, seen, 0);
                if (fiber.pendingProps) scanFbWrappedObj(fiber.pendingProps, result, seen, 0);
                if (result.dashManifest && (result.videoId || result.hdUrl)) break;
                fiber = fiber.return;
              }
            }
          }
        }
        if (result.dashManifest && (result.videoId || result.hdUrl)) break;
        domNode = domNode.parentElement;
      }

      if (result.dashManifest) {
        const parsed = parseDashManifestXmlLocal(result.dashManifest);
        result.dashVideos = parsed.videos;
        result.dashAudioUrl = parsed.audioUrl;
      }
      delete result.dashManifest;
    } catch (_) {}
    return result;
  }

  function requestFbVideoInfo(video, onDone) {
    if (!video || !isFacebookPage()) {
      if (typeof onDone === 'function') onDone(null);
      return;
    }
    ensureSiteBridges();
    const reqId = 'fb_' + (++fbReqCounter);
    pendingFbReqs.set(reqId, { video, onDone });
    video.setAttribute('data-tafim-fb-req', reqId);
    window.postMessage({ type: 'TAFIM_FB_REQ_VIDEO', reqId }, '*');

    setTimeout(() => {
      if (pendingFbReqs.has(reqId)) {
        const pending = pendingFbReqs.get(reqId);
        pendingFbReqs.delete(reqId);
        video.removeAttribute('data-tafim-fb-req');
        const fallbackInfo = extractFbInfoViaWrappedJS(video);
        if (fallbackInfo && (fallbackInfo.videoId || fallbackInfo.hdUrl || fallbackInfo.sdUrl || fallbackInfo.dashVideos.length > 0)) {
          fbVideoCache.set(video, fallbackInfo);
          if (pending && typeof pending.onDone === 'function') pending.onDone(fallbackInfo);
        } else if (pending && typeof pending.onDone === 'function') {
          pending.onDone(null);
        }
      }
    }, 350);
  }

  function isSupportedWebMediaSite() {
    const h = window.location.hostname.toLowerCase();
    return isYouTubePage() ||
      h.includes('facebook.com') || h.includes('fb.watch') || h.includes('fb.com') ||
      h.includes('instagram.com') || h.includes('tiktok.com') ||
      h.includes('twitter.com') || h.includes('x.com') ||
      h.includes('vimeo.com') || h.includes('dailymotion.com') ||
      h.includes('reddit.com') || h.includes('soundcloud.com') ||
      h.includes('bandcamp.com') || h.includes('mixcloud.com');
  }

  function getCleanBaseTitle(defaultName = 'video') {
    let baseTitle = document.title
      .replace(/[\\/:*?"<>|]/g, '_')
      .replace(/\s*-\s*YouTube Music$/i, '')
      .replace(/\s*-\s*YouTube$/i, '')
      .replace(/\s*\|\s*Facebook$/i, '')
      .trim();
    const lower = baseTitle.toLowerCase();
    if (!baseTitle || lower === 'youtube' || lower === 'youtube music' ||
        lower === 'facebook' || lower === 'watch' || lower === 'reels' || lower === 'reel') {
      baseTitle = defaultName;
    }
    return baseTitle;
  }

  function getYouTubeAudioOptions() {
    ensureSiteBridges();
    window.postMessage({ type: 'TAFIM_REQ_PAGE_FORMATS' }, '*');
    if (ytBridgeFormats.length === 0) {
      readYtFormatsViaWrappedJS();
    }
    const watchUrl = getYouTubeWatchUrl();
    let m4aFmt = null;
    let opusFmt = null;

    for (const fmt of ytBridgeFormats) {
      if (!fmt) continue;
      const mime = (fmt.mimeType || '').toLowerCase();
      if (!fmt.isAudio && !mime.startsWith('audio/')) continue;
      if (mime.includes('mp4') || fmt.itag === 140 || fmt.itag === 141 || fmt.itag === 139) {
        if (!m4aFmt || (fmt.bitrate || 0) > (m4aFmt.bitrate || 0)) m4aFmt = fmt;
      } else if (mime.includes('webm') || mime.includes('opus') || fmt.itag === 251 || fmt.itag === 250 || fmt.itag === 249) {
        if (!opusFmt || (fmt.bitrate || 0) > (opusFmt.bitrate || 0)) opusFmt = fmt;
      }
    }

    const m4aKbps = m4aFmt && m4aFmt.bitrate ? Math.round(m4aFmt.bitrate / 1000) + 'k' : '128k';
    const m4aSize = m4aFmt ? formatSize(m4aFmt.contentLength, m4aFmt.bitrate, m4aFmt.approxDurationMs) : '';

    const options = [
      {
        url: watchUrl,
        audioFormat: 'mp3',
        audioBitrate: '320',
        label: 'MP3 Audio, quality 320k',
        sizeStr: ''
      },
      {
        url: watchUrl,
        audioFormat: 'm4a',
        audioBitrate: '192',
        label: `M4A Audio, quality ${m4aKbps}`,
        sizeStr: m4aSize
      }
    ];

    if (opusFmt) {
      const opusKbps = opusFmt.bitrate ? Math.round(opusFmt.bitrate / 1000) + 'k' : '160k';
      const opusSize = formatSize(opusFmt.contentLength, opusFmt.bitrate, opusFmt.approxDurationMs);
      options.push({
        url: watchUrl,
        audioFormat: 'opus',
        audioBitrate: '160',
        label: `Opus Audio, quality ${opusKbps}`,
        sizeStr: opusSize
      });
    } else {
      options.push({
        url: watchUrl,
        audioFormat: 'wav',
        audioBitrate: '320',
        label: 'WAV Audio, Lossless PCM',
        sizeStr: ''
      });
    }

    return options;
  }

  function getGenericAudioOptions(mediaEl) {
    let directSrc = mediaEl ? (mediaEl.currentSrc || mediaEl.src || '') : '';
    if (directSrc && (directSrc.startsWith('blob:') || directSrc.startsWith('data:'))) {
      const source = mediaEl.querySelector('source');
      directSrc = (source && source.src && !source.src.startsWith('blob:')) ? source.src : '';
    }

    let bestAudioStream = tabCapturedAudioItems.length > 0 ? tabCapturedAudioItems[0] : null;
    let targetUrl = '';
    let audioStreamUrl = '';
    const socialPageUrl = getSocialVideoPageUrl(mediaEl);
    const fbInfo = (mediaEl && isFacebookPage()) ? fbVideoCache.get(mediaEl) : null;

    if (mediaEl && mediaEl.tagName === 'AUDIO' && directSrc) {
      targetUrl = directSrc;
    } else if (isFacebookPage()) {
      if (fbInfo && fbInfo.dashAudioUrl) {
        targetUrl = fbInfo.dashAudioUrl;
        audioStreamUrl = fbInfo.dashAudioUrl;
      } else if (socialPageUrl) {
        targetUrl = socialPageUrl;
      } else if (fbInfo && (fbInfo.hdUrl || fbInfo.sdUrl)) {
        targetUrl = fbInfo.hdUrl || fbInfo.sdUrl;
      } else if (tabCapturedAudioUrl) {
        targetUrl = tabCapturedAudioUrl;
        audioStreamUrl = tabCapturedAudioUrl;
      } else if (tabCapturedMedia.length > 0 && tabCapturedMedia[0].url) {
        targetUrl = tabCapturedMedia[0].url;
      }
    } else if (tabCapturedAudioUrl) {
      targetUrl = tabCapturedAudioUrl;
      audioStreamUrl = tabCapturedAudioUrl;
    } else if (socialPageUrl) {
      targetUrl = socialPageUrl;
    } else if (isSupportedWebMediaSite()) {
      targetUrl = window.location.href;
    } else if (tabCapturedMedia.length > 0 && tabCapturedMedia[0].url) {
      targetUrl = tabCapturedMedia[0].url;
    } else if (directSrc) {
      targetUrl = directSrc;
    }

    if (!targetUrl) return [];

    const origSize = bestAudioStream && bestAudioStream.sizeStr ? bestAudioStream.sizeStr : '';
    const origExt = (bestAudioStream && bestAudioStream.ext) ? bestAudioStream.ext : 'm4a';
    const origLabel = (bestAudioStream && bestAudioStream.container)
      ? `${bestAudioStream.container}, ${bestAudioStream.quality || 'Original'}`
      : 'M4A Audio, Original';

    return [
      {
        url: targetUrl,
        audioUrl: audioStreamUrl,
        audioFormat: 'mp3',
        audioBitrate: '320',
        label: 'MP3 Audio, quality 320k',
        sizeStr: ''
      },
      {
        url: targetUrl,
        audioUrl: audioStreamUrl,
        audioFormat: origExt === 'mp3' ? 'm4a' : origExt,
        audioBitrate: '192',
        label: origExt === 'mp3' ? 'M4A Audio, quality 192k' : origLabel,
        sizeStr: origExt === 'mp3' ? '' : origSize
      }
    ];
  }

  function getYouTubeWatchUrl() {
    try {
      const u = new URL(window.location.href);
      if (u.hostname.includes('youtu.be')) {
        return 'https://www.youtube.com/watch?v=' + u.pathname.replace(/\//g, '');
      }
      if (u.pathname.startsWith('/shorts/')) {
        const id = u.pathname.split('/').filter(Boolean)[1];
        if (id) return 'https://www.youtube.com/watch?v=' + id;
      }
      const v = u.searchParams.get('v');
      if (v) return 'https://www.youtube.com/watch?v=' + v;
    } catch (_) {}
    return window.location.href;
  }

  function parseQualityHeight(quality) {
    const m = String(quality || '').match(/(\d{3,4})\s*p/i);
    return m ? parseInt(m[1], 10) : 0;
  }

  function formatSize(bytes, bitrate, durationMs) {
    let n = parseInt(bytes, 10);
    if (!n && bitrate && durationMs) {
      n = (bitrate * (durationMs / 1000)) / 8;
    }
    if (!n || n <= 0) return '';
    return (n / (1024 * 1024)).toFixed(1) + ' MB';
  }

  const YOUTUBE_QL_MAP = {
    'highres': 2160,
    'hd2880': 2880,
    'hd2160': 2160,
    'hd1440': 1440,
    'hd1080': 1080,
    'hd720': 720,
    'large': 480,
    'medium': 360,
    'small': 240,
    'tiny': 144
  };

  function getYouTubeRealQualities() {
    ensureSiteBridges();
    window.postMessage({ type: 'TAFIM_REQ_PAGE_FORMATS' }, '*');
    if (ytBridgeFormats.length === 0) {
      readYtFormatsViaWrappedJS();
    }

    const heightsMap = new Map();

    for (const fmt of ytBridgeFormats) {
      if (!fmt || fmt.isAudio) continue;
      const mime = (fmt.mimeType || '').toLowerCase();
      if (mime.startsWith('audio/')) continue;

      const height = fmt.height || parseQualityHeight(fmt.qualityLabel || fmt.quality);
      if (height && height >= 144) {
        const sz = formatSize(fmt.contentLength, fmt.bitrate, fmt.approxDurationMs);
        if (!heightsMap.has(height) || (sz && !heightsMap.get(height).sizeStr)) {
          heightsMap.set(height, { height, sizeStr: sz });
        }
      }
    }

    for (const ql of ytBridgeQualityLevels) {
      const h = YOUTUBE_QL_MAP[ql];
      if (h && !heightsMap.has(h)) {
        heightsMap.set(h, { height: h, sizeStr: '' });
      }
    }

    if (heightsMap.size === 0) {
      [1080, 720, 480, 360, 240, 144].forEach(h => {
        heightsMap.set(h, { height: h, sizeStr: '' });
      });
    }

    const sorted = Array.from(heightsMap.values()).sort((a, b) => b.height - a.height);
    return sorted.map(item => ({
      url: getYouTubeWatchUrl(),
      isDash: true,
      container: 'MP4 file',
      quality: item.height >= 720 ? `quality ${item.height}p HD` : `quality ${item.height}p`,
      sizeStr: item.sizeStr || '',
      height: item.height
    }));
  }

  function getSocialVideoPageUrl(mediaEl) {
    const href = window.location.href;
    const h = window.location.hostname.toLowerCase();
    if (h.includes('facebook.com') || h.includes('fb.watch') || h.includes('fb.com')) {
      const fbInfo = mediaEl ? fbVideoCache.get(mediaEl) : null;
      if (fbInfo) {
        if (fbInfo.permalinkUrl) return fbInfo.permalinkUrl;
        if (fbInfo.videoId) {
          if (href.toLowerCase().includes('/reel/')) {
            return 'https://www.facebook.com/reel/' + fbInfo.videoId;
          }
          return 'https://www.facebook.com/watch/?v=' + fbInfo.videoId;
        }
      }
      const lower = href.toLowerCase();
      if (lower.includes('/watch') || lower.includes('/reel/') || lower.includes('/videos/') ||
          lower.includes('fb.watch/') || lower.includes('/share/r/') || lower.includes('/share/v/') ||
          lower.includes('story.php') || lower.includes('permalink.php')) {
        return href;
      }
      if (mediaEl && typeof mediaEl.closest === 'function') {
        const card = mediaEl.closest('[role="article"], [data-pagelet], .x1yztbdb, .x1lliihq');
        if (card) {
          const link = card.querySelector('a[href*="/videos/"], a[href*="/reel/"], a[href*="/watch/?v="], a[href*="/watch?v="]');
          if (link && link.href) {
            return link.href.split('&__cft__')[0];
          }
        }
      }
      return '';
    }
    if (isSupportedWebMediaSite()) {
      return href;
    }
    return '';
  }

  function getFacebookVideoQualities(video) {
    let fbInfo = video ? fbVideoCache.get(video) : null;
    if (!fbInfo && video) {
      const syncInfo = extractFbInfoViaWrappedJS(video);
      if (syncInfo && (syncInfo.videoId || syncInfo.hdUrl || syncInfo.sdUrl || syncInfo.dashVideos.length > 0)) {
        fbVideoCache.set(video, syncInfo);
        fbInfo = syncInfo;
      }
    }
    const pageUrl = getSocialVideoPageUrl(video);

    if (fbInfo && Array.isArray(fbInfo.dashVideos) && fbInfo.dashVideos.length > 0 && fbInfo.dashAudioUrl) {
      return uniqueGenericQualities(fbInfo.dashVideos.map(v => ({
        ...v,
        audioUrl: fbInfo.dashAudioUrl,
        isDash: true,
        pageUrlOverride: pageUrl || window.location.href
      })));
    }

    if (fbInfo && (fbInfo.hdUrl || fbInfo.sdUrl)) {
      const items = [];
      if (fbInfo.hdUrl) {
        items.push({
          url: fbInfo.hdUrl,
          audioUrl: '',
          isDash: false,
          container: 'MP4 file',
          quality: 'quality HD',
          sizeStr: '',
          height: 720,
          pageUrlOverride: pageUrl || window.location.href
        });
      }
      if (fbInfo.sdUrl) {
        items.push({
          url: fbInfo.sdUrl,
          audioUrl: '',
          isDash: false,
          container: 'MP4 file',
          quality: 'quality SD (360p)',
          sizeStr: '',
          height: 360,
          pageUrlOverride: pageUrl || window.location.href
        });
      }
      return items;
    }

    if (pageUrl) {
      return [
        {
          url: pageUrl,
          audioUrl: '',
          isDash: false,
          container: 'MP4 file',
          quality: 'quality Best HD',
          sizeStr: '',
          height: 0,
          pageUrlOverride: pageUrl
        },
        {
          url: pageUrl,
          audioUrl: '',
          isDash: false,
          container: 'MP4 file',
          quality: 'quality 720p HD',
          sizeStr: '',
          height: 720,
          pageUrlOverride: pageUrl
        },
        {
          url: pageUrl,
          audioUrl: '',
          isDash: false,
          container: 'MP4 file',
          quality: 'quality 480p',
          sizeStr: '',
          height: 480,
          pageUrlOverride: pageUrl
        }
      ];
    }

    const matched = tabCapturedMedia.filter(cm => cm && cm.url && (!cm.isDash || cm.audioUrl || tabCapturedAudioUrl));
    return uniqueGenericQualities(matched);
  }

  function uniqueGenericQualities(items) {
    const byKey = new Map();
    for (const item of items) {
      if (!item || !item.url) continue;
      const height = item.height || parseQualityHeight(item.quality);
      const key = (height && height > 0) ? ('h:' + height) : ('u:' + item.url.split('?')[0]);
      if (!byKey.has(key)) {
        const container = (item.container || 'MP4 file').includes('WebM') ? 'WebM file' : 'MP4 file';
        const quality = (height && height > 0)
          ? (height >= 720 ? `quality ${height}p HD` : `quality ${height}p`)
          : (item.quality || 'quality HD');
        byKey.set(key, {
          ...item,
          height: height || 0,
          container,
          quality
        });
      }
    }
    return Array.from(byKey.values()).sort((a, b) => (b.height || 0) - (a.height || 0));
  }

  // 3. Floating Bar & Resolution Dropdown Menu
  function createDownloadBtn(video) {
    if (trackedVideos.has(video)) return;
    trackedVideos.add(video);

    const isAudioEl = (video.tagName === 'AUDIO');
    let isBarDismissed = false;

    const container = document.createElement('div');
    container.className = 'tafim-video-container';

    const barIconHtml = isAudioEl
      ? '<span class="tafim-bar-audio-icon">♪</span>'
      : '<span class="tafim-bar-play">▶</span>';
    const barLabelText = isAudioEl ? 'Download this audio' : 'Download this video';

    container.innerHTML = `
      <div class="tafim-video-bar">
        ${barIconHtml}
        <span class="tafim-bar-label">${barLabelText}</span>
        <span class="tafim-bar-divider"></span>
        <span class="tafim-bar-btn tafim-bar-help" title="About">?</span>
        <span class="tafim-bar-btn tafim-bar-close" title="Close">✕</span>
      </div>
      <div class="tafim-dropdown-menu">
        <div class="tafim-menu-header">${isAudioEl ? 'Download Audio (MP3)' : 'Download all'}</div>
        <div class="tafim-menu-divider"></div>
        <div class="tafim-menu-items-list"></div>
      </div>
    `;

    document.body.appendChild(container);

    const bar = container.querySelector('.tafim-video-bar');
    const dropdown = container.querySelector('.tafim-dropdown-menu');
    const itemsList = container.querySelector('.tafim-menu-items-list');
    const btnClose = container.querySelector('.tafim-bar-close');
    const btnHeader = container.querySelector('.tafim-menu-header');

    function isFullscreenActive() {
      if (isAudioEl) return false;
      return !!(
        document.fullscreenElement ||
        document.webkitFullscreenElement ||
        document.mozFullScreenElement ||
        document.msFullscreenElement ||
        (video.clientWidth >= window.innerWidth - 10 && video.clientHeight >= window.innerHeight - 10)
      );
    }

    function getAnchorRect() {
      let rect = video.getBoundingClientRect();
      if (!isAudioEl && window.location.hostname === 'music.youtube.com' && (rect.width < 120 || rect.height < 80)) {
        const ytMusicAnchor = document.querySelector('#song-image, ytmusic-player #player, ytmusic-player');
        if (ytMusicAnchor) {
          rect = ytMusicAnchor.getBoundingClientRect();
        }
      }
      return rect;
    }

    function updatePosition() {
      if (!showPanelEnabled || isBarDismissed || !video || !video.isConnected || isFullscreenActive()) {
        container.style.display = 'none';
        return;
      }

      const rect = getAnchorRect();
      const minW = isAudioEl ? 80 : 120;
      const minH = isAudioEl ? 20 : 80;
      if (rect.width < minW || rect.height < minH || rect.top > window.innerHeight || rect.bottom < 0) {
        container.style.display = 'none';
        return;
      }

      container.style.display = 'inline-block';
      container.style.top = `${window.scrollY + rect.top + (isAudioEl ? 4 : 8)}px`;
      container.style.left = `${window.scrollX + rect.right - bar.offsetWidth - 12}px`;
    }

    updatePosition();
    window.addEventListener('scroll', updatePosition, { passive: true });
    window.addEventListener('resize', updatePosition, { passive: true });
    document.addEventListener('fullscreenchange', () => {
      if (isFullscreenActive()) {
        container.style.display = 'none';
      } else if (!isBarDismissed) {
        showBarTemporarily(6000);
      }
    });

    let hideTimer = null;
    let isMouseOver = false;

    function showBarTemporarily(durationMs = 10000) {
      if (isBarDismissed || isFullscreenActive()) {
        container.style.display = 'none';
        return;
      }

      updatePosition();
      container.style.display = 'inline-block';
      container.style.opacity = '1';
      container.style.pointerEvents = 'auto';

      clearTimeout(hideTimer);
      if (!isMouseOver && !dropdown.classList.contains('active')) {
        hideTimer = setTimeout(() => {
          if (!isMouseOver && !dropdown.classList.contains('active')) {
            container.style.opacity = '0';
            container.style.pointerEvents = 'none';
          }
        }, durationMs);
      }
    }

    video.addEventListener('play', () => {
      if (isFacebookPage()) requestFbVideoInfo(video);
      if (!isBarDismissed) showBarTemporarily(10000);
    });
    video.addEventListener('mouseenter', () => {
      if (isFacebookPage() && !fbVideoCache.has(video)) requestFbVideoInfo(video);
      if (!isBarDismissed) showBarTemporarily(10000);
    });
    video.addEventListener('mousemove', () => {
      if (!isBarDismissed) showBarTemporarily(10000);
    });

    video.addEventListener('loadeddata', () => {
      isBarDismissed = false;
      if (isFacebookPage()) requestFbVideoInfo(video);
      showBarTemporarily(8000);
    });
    if (isFacebookPage()) {
      requestFbVideoInfo(video);
    }

    document.addEventListener('yt-navigate-finish', () => {
      isBarDismissed = false;
      dropdown.classList.remove('active');
      ensureSiteBridges();
      setTimeout(() => showBarTemporarily(8000), 500);
    });

    container.addEventListener('mouseenter', () => {
      if (isBarDismissed) return;
      isMouseOver = true;
      clearTimeout(hideTimer);
      container.style.opacity = '1';
      container.style.pointerEvents = 'auto';
    });

    container.addEventListener('mouseleave', () => {
      isMouseOver = false;
      if (!dropdown.classList.contains('active') && !isBarDismissed) {
        showBarTemporarily(4000);
      }
    });

    showBarTemporarily(10000);

    btnClose.addEventListener('click', (e) => {
      e.preventDefault();
      e.stopPropagation();
      isBarDismissed = true;
      dropdown.classList.remove('active');
      container.style.display = 'none';
      container.style.opacity = '0';
      container.style.pointerEvents = 'none';
      clearTimeout(hideTimer);
    });

    function populateDropdown() {
      itemsList.innerHTML = '';

      let unique = [];

      if (!isAudioEl) {
        if (isYouTubePage()) {
          unique = getYouTubeRealQualities();
        } else if (isFacebookPage()) {
          unique = getFacebookVideoQualities(video);
        } else {
          const combined = [];
          for (const cm of tabCapturedMedia) {
            if (!cm || !cm.url) continue;
            combined.push(cm);
          }
          unique = uniqueGenericQualities(combined);

          if (unique.length === 0) {
            let vSrc = video.currentSrc || video.src;
            if (!vSrc || vSrc.startsWith('blob:') || vSrc.startsWith('data:')) {
              const source = video.querySelector('source');
              if (source && source.src && !source.src.startsWith('blob:')) {
                vSrc = source.src;
              }
            }
            if (vSrc && !vSrc.startsWith('blob:')) {
              unique = [{
                url: vSrc,
                audioUrl: tabCapturedAudioUrl || '',
                isDash: !!tabCapturedAudioUrl,
                container: 'MP4 file',
                quality: video.videoHeight > 0 ? `quality ${video.videoHeight}p` : 'quality original',
                sizeStr: '',
                height: video.videoHeight || 0
              }];
            }
          }

          const socialVideoUrl = getSocialVideoPageUrl(video);
          if (socialVideoUrl && !unique.some(u => u.url === socialVideoUrl)) {
            if (unique.length === 0) {
              unique.push({
                url: socialVideoUrl,
                audioUrl: '',
                isDash: false,
                container: 'MP4 file',
                quality: 'quality Best HD',
                sizeStr: '',
                height: 0,
                pageUrlOverride: socialVideoUrl
              });
            }
          }
        }
      }

      const audioOptions = isYouTubePage() ? getYouTubeAudioOptions() : getGenericAudioOptions(video);

      if (unique.length === 0 && audioOptions.length === 0) {
        const emptyItem = document.createElement('div');
        emptyItem.className = 'tafim-menu-item';
        emptyItem.textContent = isYouTubePage()
          ? 'Reading video qualities...'
          : 'Analyzing streams... play media for 2s';
        itemsList.appendChild(emptyItem);
        return;
      }

      unique.forEach((item, index) => {
        const row = document.createElement('div');
        row.className = 'tafim-menu-item';

        const sizeLabel = item.sizeStr ? ` (${item.sizeStr})` : '';
        const itemText = `${index + 1}. ${item.container}, ${item.quality}${sizeLabel}`;

        row.innerHTML = `<span class="tafim-menu-item-text">${itemText}</span>`;

        row.addEventListener('click', (e) => {
          e.preventDefault();
          e.stopPropagation();
          dropdown.classList.remove('active');

          const baseTitle = getCleanBaseTitle('video');
          const finalName = baseTitle + '.mp4';
          const height = item.height || parseQualityHeight(item.quality);
          showToast(`Sending ${item.quality} to Tafim...`, '#1e90ff');

          if (isYouTubePage()) {
            sendToTafim(getYouTubeWatchUrl(), finalName, '', false, height, false, '', '');
          } else {
            const chosenAudio = item.isDash ? (item.audioUrl || (isFacebookPage() ? '' : tabCapturedAudioUrl) || '') : '';
            const pageOverride = item.pageUrlOverride || getSocialVideoPageUrl(video) || '';
            sendToTafim(item.url, finalName, chosenAudio, item.isDash && !!chosenAudio, height, false, '', '', pageOverride);
          }
        });

        itemsList.appendChild(row);
      });

      if (audioOptions.length > 0) {
        if (unique.length > 0) {
          const div = document.createElement('div');
          div.className = 'tafim-menu-divider';
          itemsList.appendChild(div);
        }
        const secTitle = document.createElement('div');
        secTitle.className = 'tafim-menu-section-title';
        secTitle.textContent = 'Audio Downloader';
        itemsList.appendChild(secTitle);

        audioOptions.forEach((opt) => {
          const row = document.createElement('div');
          row.className = 'tafim-menu-item';
          const sizeLabel = opt.sizeStr ? ` (${opt.sizeStr})` : '';
          row.innerHTML = `<span class="tafim-menu-item-text"><span class="tafim-audio-icon">♪</span>${opt.label}${sizeLabel}</span>`;

          row.addEventListener('click', (e) => {
            e.preventDefault();
            e.stopPropagation();
            dropdown.classList.remove('active');

            const baseTitle = getCleanBaseTitle('audio');
            const finalName = `${baseTitle}.${opt.audioFormat}`;
            const pageOverride = getSocialVideoPageUrl(video) || '';
            showToast(`Sending ${opt.audioFormat.toUpperCase()} audio to Tafim...`, '#7c3aed');
            sendToTafim(opt.url, finalName, opt.audioUrl || '', false, 0, true, opt.audioFormat, opt.audioBitrate || '320', pageOverride);
          });

          itemsList.appendChild(row);
        });
      }
    }

    bar.addEventListener('click', (e) => {
      e.preventDefault();
      e.stopPropagation();

      const isActive = dropdown.classList.contains('active');
      if (isActive) {
        dropdown.classList.remove('active');
      } else {
        if (isFacebookPage()) {
          requestFbVideoInfo(video, () => {
            if (dropdown.classList.contains('active')) populateDropdown();
          });
        }
        populateDropdown();
        dropdown.classList.add('active');
        clearTimeout(hideTimer);
      }
    });

    btnHeader.addEventListener('click', (e) => {
      e.preventDefault();
      e.stopPropagation();
      dropdown.classList.remove('active');

      const baseTitle = getCleanBaseTitle(isAudioEl ? 'audio' : 'video');

      if (isAudioEl) {
        const audioOpts = isYouTubePage() ? getYouTubeAudioOptions() : getGenericAudioOptions(video);
        if (audioOpts.length > 0) {
          const opt = audioOpts[0];
          sendToTafim(opt.url, `${baseTitle}.mp3`, opt.audioUrl || '', false, 0, true, 'mp3', '320');
        } else {
          showToast('No audio stream available yet.', '#e67e22');
        }
        return;
      }

      if (isYouTubePage()) {
        sendToTafim(getYouTubeWatchUrl(), baseTitle + '.mp4', '', false, 0, false, '', '');
      } else if (isFacebookPage()) {
        const fbOpts = getFacebookVideoQualities(video);
        if (fbOpts.length > 0) {
          const target = fbOpts[0];
          const chosenAudio = target.isDash ? (target.audioUrl || '') : '';
          sendToTafim(target.url, baseTitle + '.mp4', chosenAudio, target.isDash && !!chosenAudio, target.height || 0, false, '', '', target.pageUrlOverride || getSocialVideoPageUrl(video) || '');
        } else {
          showToast('No media stream available yet. Play video for 2s.', '#e67e22');
        }
      } else if (tabCapturedMedia.length > 0 && tabCapturedMedia[0].url) {
        const target = tabCapturedMedia[0];
        const pageOverride = getSocialVideoPageUrl(video) || '';
        sendToTafim(target.url, baseTitle + '.mp4', target.audioUrl || tabCapturedAudioUrl || '', true, target.height || parseQualityHeight(target.quality), false, '', '', pageOverride);
      } else {
        const socialVideoUrl = getSocialVideoPageUrl(video);
        if (socialVideoUrl) {
          sendToTafim(socialVideoUrl, baseTitle + '.mp4', '', false, 0, false, '', '', socialVideoUrl);
        } else {
          showToast('No media stream available yet. Play video for 2s.', '#e67e22');
        }
      }
    });

    document.addEventListener('click', (e) => {
      if (!container.contains(e.target)) {
        dropdown.classList.remove('active');
      }
    });
  }

  function sendToTafim(url, filename, audioUrl, isDash, qualityHeight, audioOnly, audioFormat, audioBitrate, pageUrlOverride) {
    if (!url) {
      showToast('No media stream URL available', '#e74c3c');
      return;
    }

    const effectivePageUrl = pageUrlOverride || window.location.href;
    showToast('Sending to Tafim...', '#1e90ff');

    const tryDirectHttp = () => {
      fetch('http://127.0.0.1:9898/download', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          url: url,
          audioUrl: audioUrl || '',
          isDash: !audioOnly && (!!isDash || !!audioUrl),
          filename: filename,
          pageUrl: effectivePageUrl,
          userAgent: navigator.userAgent,
          cookies: document.cookie || '',
          qualityHeight: audioOnly ? 0 : (qualityHeight || 0),
          audioOnly: !!audioOnly,
          audioFormat: audioFormat || 'mp3',
          audioBitrate: audioBitrate || '320'
        })
      })
      .then(r => r.json())
      .then(d => {
        if (d && d.success) {
          showToast('✅ Download started in Tafim!', '#2ecc71');
        } else {
          showToast('⚠️ Could not start download. Is Tafim running?', '#e67e22');
        }
      })
      .catch(() => {
        showToast('⚠️ Could not connect to Tafim (127.0.0.1:9898). Please open Tafim.exe!', '#e74c3c');
      });
    };

    if (typeof chrome !== 'undefined' && chrome.runtime && chrome.runtime.sendMessage) {
      try {
        chrome.runtime.sendMessage({
          action: 'triggerDownload',
          url: url,
          audioUrl: audioUrl || '',
          isDash: !audioOnly && (!!isDash || !!audioUrl),
          filename: filename,
          pageUrl: effectivePageUrl,
          userAgent: navigator.userAgent,
          cookies: document.cookie || '',
          qualityHeight: audioOnly ? 0 : (qualityHeight || 0),
          audioOnly: !!audioOnly,
          audioFormat: audioFormat || 'mp3',
          audioBitrate: audioBitrate || '320'
        }, (res) => {
          if (chrome.runtime.lastError || !res || !res.success) {
            tryDirectHttp();
          } else {
            showToast('✅ Download started in Tafim!', '#2ecc71');
          }
        });
        return;
      } catch (_) {
        tryDirectHttp();
        return;
      }
    }

    tryDirectHttp();
  }

  function showToast(message, color = '#1e90ff') {
    const existing = document.querySelector('.tafim-toast-notification');
    if (existing) existing.remove();

    const toast = document.createElement('div');
    toast.className = 'tafim-toast-notification';
    toast.style.borderLeftColor = color;
    toast.textContent = message;
    document.body.appendChild(toast);

    setTimeout(() => {
      if (toast.isConnected) toast.remove();
    }, 3500);
  }

  function scanMedia() {
    ensureSiteBridges();
    const mediaEls = document.querySelectorAll('video, audio');
    mediaEls.forEach(el => {
      const isAudio = el.tagName === 'AUDIO';
      if (isAudio) {
        const rect = el.getBoundingClientRect();
        const isVisibleAudio = el.controls || (rect.width >= 80 && rect.height >= 20);
        if (!isVisibleAudio) return;
      }
      if (el.src || el.currentSrc || el.querySelector('source') || el.duration > 0) {
        createDownloadBtn(el);
      } else {
        el.addEventListener('play', () => createDownloadBtn(el), { once: true });
        el.addEventListener('loadeddata', () => createDownloadBtn(el), { once: true });
      }
    });
  }

  scanMedia();
  const observer = new MutationObserver(() => scanMedia());
  observer.observe(document.body || document.documentElement, {
    childList: true,
    subtree: true
  });
})();
