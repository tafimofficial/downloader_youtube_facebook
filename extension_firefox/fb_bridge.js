// Tafim Facebook Main World Bridge
// Runs in Facebook page context so React player props, videoID, progressive URLs, and DASH manifests
// can be matched 1-to-1 to the exact <video> element the user clicked.

(function () {
  'use strict';
  if (window.__TAFIM_FB_BRIDGE__) return;
  window.__TAFIM_FB_BRIDGE__ = true;

  function parseDashManifestXml(xmlText) {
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
            videos.push({
              url: baseUrl,
              height,
              bandwidth,
              container,
              quality,
              isDash: true
            });
          }
        });
      });
    } catch (_) {}

    const audioUrl = bestAudio ? bestAudio.url : '';
    for (const v of videos) {
      v.audioUrl = audioUrl;
    }
    videos.sort((a, b) => (b.height - a.height) || (b.bandwidth - a.bandwidth));
    return { videos, audioUrl };
  }

  function scanObjectForFbMedia(rootObj, result, seen, depth) {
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
      if (Object.prototype.hasOwnProperty.call(rootObj, k)) {
        const val = rootObj[k];
        if (val && typeof val === 'object') {
          scanObjectForFbMedia(val, result, seen, depth + 1);
        }
      }
    }

    if (Array.isArray(rootObj)) {
      const limit = Math.min(rootObj.length, 10);
      for (let i = 0; i < limit; i++) {
        if (rootObj[i] && typeof rootObj[i] === 'object') {
          scanObjectForFbMedia(rootObj[i], result, seen, depth + 1);
        }
      }
    } else if (depth <= 2) {
      let count = 0;
      for (const k of Object.keys(rootObj)) {
        if (count++ > 45) break;
        if (k === 'children' || k === 'owner' || k === '_owner' || k === 'return' || k === 'stateNode') continue;
        const val = rootObj[k];
        if (val && typeof val === 'object') {
          scanObjectForFbMedia(val, result, seen, depth + 1);
        }
      }
    }
  }

  function extractFromVideoElement(videoEl) {
    const result = {
      videoId: '',
      permalinkUrl: '',
      hdUrl: '',
      sdUrl: '',
      dashManifest: '',
      dashVideos: [],
      dashAudioUrl: ''
    };
    if (!videoEl) return result;

    const seen = new WeakSet();
    let domNode = videoEl;
    for (let step = 0; step < 16 && domNode; step++) {
      const keys = Object.keys(domNode);
      for (const key of keys) {
        if (key.startsWith('__reactProps$') || key.startsWith('__reactFiber$') || key.startsWith('__reactInternalInstance$')) {
          let fiber = domNode[key];
          if (key.startsWith('__reactProps$')) {
            scanObjectForFbMedia(fiber, result, seen, 0);
          } else {
            for (let fStep = 0; fStep < 22 && fiber; fStep++) {
              if (fiber.memoizedProps) scanObjectForFbMedia(fiber.memoizedProps, result, seen, 0);
              if (fiber.pendingProps) scanObjectForFbMedia(fiber.pendingProps, result, seen, 0);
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
      const parsed = parseDashManifestXml(result.dashManifest);
      result.dashVideos = parsed.videos;
      result.dashAudioUrl = parsed.audioUrl;
    }
    delete result.dashManifest;
    return result;
  }

  window.addEventListener('message', (event) => {
    if (event.source !== window || !event.data || event.data.type !== 'TAFIM_FB_REQ_VIDEO') return;
    const reqId = event.data.reqId;
    if (!reqId) return;
    const el = document.querySelector(`video[data-tafim-fb-req="${reqId}"]`);
    if (el) {
      el.removeAttribute('data-tafim-fb-req');
    }
    const info = extractFromVideoElement(el);
    window.postMessage({
      type: 'TAFIM_FB_VIDEO_DATA',
      reqId: reqId,
      info: info
    }, '*');
  });
})();
