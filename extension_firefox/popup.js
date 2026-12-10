document.addEventListener('DOMContentLoaded', () => {
  const statusEl = document.getElementById('status');
  const statusText = document.getElementById('status-text');
  const btnTest = document.getElementById('btnTest');
  const chkDownloads = document.getElementById('chkDownloads');
  const chkVideo = document.getElementById('chkVideo');
  const selAudioFmt = document.getElementById('selAudioFmt');
  const btnDownloadPageVideo = document.getElementById('btnDownloadPageVideo');
  const btnDownloadPageAudio = document.getElementById('btnDownloadPageAudio');
  const streamsList = document.getElementById('streamsList');
  const feedbackEl = document.getElementById('popupFeedback');

  let activeTab = null;
  let tabMedia = [];
  let tabAudioItems = [];
  let tabAudioUrl = '';

  function setFeedback(text, color = '#475569') {
    feedbackEl.style.color = color;
    feedbackEl.textContent = text;
  }

  function checkConnection() {
    fetch('http://127.0.0.1:9898/ping')
      .then(res => res.json())
      .then(() => {
        statusEl.className = 'status-badge status-connected';
        statusText.textContent = 'Connected to Tafim';
      })
      .catch(() => {
        statusEl.className = 'status-badge status-disconnected';
        statusText.textContent = 'Tafim Disconnected';
      });
  }

  chrome.storage.local.get({ captureDownloads: true, showVideoPanel: true, preferredAudioFmt: 'mp3' }, (res) => {
    chkDownloads.checked = res.captureDownloads !== false;
    chkVideo.checked = res.showVideoPanel !== false;
    if (res.preferredAudioFmt) selAudioFmt.value = res.preferredAudioFmt;
  });

  chkDownloads.addEventListener('change', () => {
    chrome.storage.local.set({ captureDownloads: chkDownloads.checked });
  });
  chkVideo.addEventListener('change', () => {
    chrome.storage.local.set({ showVideoPanel: chkVideo.checked });
  });
  selAudioFmt.addEventListener('change', () => {
    chrome.storage.local.set({ preferredAudioFmt: selAudioFmt.value });
    renderStreams();
  });

  function isSupportedPageUrl(url) {
    if (!url) return false;
    const u = url.toLowerCase();
    return u.includes('youtube.com/watch') || u.includes('youtu.be/') ||
      u.includes('youtube.com/shorts') || u.includes('music.youtube.com/') ||
      u.includes('facebook.com/') || u.includes('fb.watch/') ||
      u.includes('instagram.com/') || u.includes('tiktok.com/') ||
      u.includes('twitter.com/') || u.includes('x.com/') ||
      u.includes('vimeo.com/') || u.includes('dailymotion.com/') ||
      u.includes('reddit.com/') || u.includes('soundcloud.com/') ||
      u.includes('bandcamp.com/') || u.includes('mixcloud.com/');
  }

  function cleanTitle(rawTitle, fallback) {
    const t = String(rawTitle || '')
      .replace(/[\\/:*?"<>|]/g, '_')
      .replace(/\s*-\s*YouTube Music$/i, '')
      .replace(/\s*-\s*YouTube$/i, '')
      .trim();
    return t || fallback;
  }

  function dispatchDownload({ url, filename, audioUrl = '', isDash = false, qualityHeight = 0, audioOnly = false, audioFormat = 'mp3', audioBitrate = '320' }) {
    setFeedback('Sending to Tafim...', '#1e90ff');
    chrome.runtime.sendMessage({
      action: 'triggerDownload',
      url,
      filename,
      audioUrl,
      isDash,
      qualityHeight,
      audioOnly,
      audioFormat,
      audioBitrate,
      pageUrl: activeTab ? activeTab.url : ''
    }, (res) => {
      if (chrome.runtime.lastError || !res || !res.success) {
        setFeedback('Could not start download. Ensure Tafim.exe is running.', '#dc2626');
      } else {
        setFeedback('Download started in Tafim!', '#16a34a');
      }
    });
  }

  function renderStreams() {
    streamsList.innerHTML = '';

    for (const v of tabMedia) {
      const row = document.createElement('div');
      row.className = 'stream-item';
      const lbl = document.createElement('span');
      lbl.className = 'stream-label';
      const sz = v.sizeStr ? ` (${v.sizeStr})` : '';
      lbl.textContent = `▶ ${v.container || 'MP4'} - ${v.quality || 'HD'}${sz}`;
      const btn = document.createElement('button');
      btn.className = 'stream-dl-btn';
      btn.textContent = 'MP4';
      btn.addEventListener('click', () => {
        const base = cleanTitle(activeTab?.title, 'video');
        const chosenAudio = v.audioUrl || tabAudioUrl || '';
        dispatchDownload({
          url: v.url,
          audioUrl: chosenAudio,
          isDash: v.isDash || !!chosenAudio,
          qualityHeight: v.height || 0,
          filename: `${base}.mp4`,
          audioOnly: false
        });
      });
      row.appendChild(lbl);
      row.appendChild(btn);
      streamsList.appendChild(row);
    }

    for (const a of tabAudioItems) {
      const row = document.createElement('div');
      row.className = 'stream-item';
      const lbl = document.createElement('span');
      lbl.className = 'stream-label';
      const sz = a.sizeStr ? ` (${a.sizeStr})` : '';
      lbl.textContent = `♪ ${a.container || 'Audio'} - ${a.quality || 'Stream'}${sz}`;
      const btn = document.createElement('button');
      btn.className = 'stream-dl-btn is-audio';
      btn.textContent = selAudioFmt.value.toUpperCase();
      btn.addEventListener('click', () => {
        const fmt = selAudioFmt.value || 'mp3';
        const base = cleanTitle(activeTab?.title, 'audio');
        dispatchDownload({
          url: a.url,
          audioUrl: a.url,
          filename: `${base}.${fmt}`,
          audioOnly: true,
          audioFormat: fmt,
          audioBitrate: '320'
        });
      });
      row.appendChild(lbl);
      row.appendChild(btn);
      streamsList.appendChild(row);
    }

    if (tabMedia.length > 0 && tabAudioItems.length === 0) {
      const firstVid = tabMedia[0];
      const row = document.createElement('div');
      row.className = 'stream-item';
      const lbl = document.createElement('span');
      lbl.className = 'stream-label';
      lbl.textContent = `♪ ${firstVid.quality || 'Video stream'} (Extract audio)`;
      const btn = document.createElement('button');
      btn.className = 'stream-dl-btn is-audio';
      btn.textContent = selAudioFmt.value.toUpperCase();
      btn.addEventListener('click', () => {
        const fmt = selAudioFmt.value || 'mp3';
        const base = cleanTitle(activeTab?.title, 'audio');
        dispatchDownload({
          url: firstVid.audioUrl || firstVid.url,
          audioUrl: firstVid.audioUrl || '',
          filename: `${base}.${fmt}`,
          audioOnly: true,
          audioFormat: fmt,
          audioBitrate: '320'
        });
      });
      row.appendChild(lbl);
      row.appendChild(btn);
      streamsList.appendChild(row);
    }
  }

  chrome.tabs.query({ active: true, currentWindow: true }, (tabs) => {
    activeTab = tabs && tabs[0] ? tabs[0] : null;
    if (!activeTab) {
      btnDownloadPageVideo.disabled = true;
      btnDownloadPageAudio.disabled = true;
      return;
    }

    chrome.runtime.sendMessage({ action: 'getCapturedMedia', tabId: activeTab.id }, (resp) => {
      if (resp) {
        tabMedia = Array.isArray(resp.media) ? resp.media : [];
        tabAudioItems = Array.isArray(resp.audioItems) ? resp.audioItems : [];
        tabAudioUrl = resp.audio || '';
      }
      const canDownloadAudio = isSupportedPageUrl(activeTab.url) || tabAudioItems.length > 0 || tabMedia.length > 0 || !!tabAudioUrl;
      const canDownloadVideo = isSupportedPageUrl(activeTab.url) || tabMedia.length > 0;
      btnDownloadPageAudio.disabled = !canDownloadAudio;
      btnDownloadPageVideo.disabled = !canDownloadVideo;
      if (!canDownloadAudio && !canDownloadVideo) {
        setFeedback('Open YouTube, Facebook, SoundCloud, or play media.');
      }
      renderStreams();
    });
  });

  function isDirectSocialVideoUrl(url) {
    if (!url) return false;
    const u = url.toLowerCase();
    if (u.includes('youtube.com/watch') || u.includes('youtu.be/') || u.includes('youtube.com/shorts') || u.includes('music.youtube.com/')) {
      return true;
    }
    if ((u.includes('facebook.com/') || u.includes('fb.com/')) &&
        (u.includes('/watch') || u.includes('/reel/') || u.includes('/videos/') || u.includes('/share/') || u.includes('story.php') || u.includes('permalink.php'))) {
      return true;
    }
    if (u.includes('fb.watch/') || u.includes('instagram.com/reel') || u.includes('instagram.com/p/') ||
        u.includes('tiktok.com/@') || u.includes('x.com/') && u.includes('/status/') ||
        u.includes('twitter.com/') && u.includes('/status/') ||
        u.includes('vimeo.com/') || u.includes('soundcloud.com/')) {
      return true;
    }
    return false;
  }

  btnDownloadPageVideo.addEventListener('click', () => {
    if (!activeTab) return;
    const base = cleanTitle(activeTab.title, 'video');
    if (isDirectSocialVideoUrl(activeTab.url)) {
      dispatchDownload({
        url: activeTab.url,
        filename: `${base}.mp4`,
        audioOnly: false
      });
    } else if (tabMedia.length > 0) {
      const target = tabMedia[0];
      const chosenAudio = target.audioUrl || tabAudioUrl || '';
      dispatchDownload({
        url: target.url,
        audioUrl: chosenAudio,
        isDash: target.isDash || !!chosenAudio,
        qualityHeight: target.height || 0,
        filename: `${base}.mp4`,
        audioOnly: false
      });
    } else if (isSupportedPageUrl(activeTab.url)) {
      dispatchDownload({
        url: activeTab.url,
        filename: `${base}.mp4`,
        audioOnly: false
      });
    }
  });

  btnDownloadPageAudio.addEventListener('click', () => {
    if (!activeTab) return;
    const fmt = selAudioFmt.value || 'mp3';
    const base = cleanTitle(activeTab.title, 'audio');

    if (isSupportedPageUrl(activeTab.url)) {
      dispatchDownload({
        url: activeTab.url,
        filename: `${base}.${fmt}`,
        audioOnly: true,
        audioFormat: fmt,
        audioBitrate: '320'
      });
    } else if (tabAudioUrl || tabAudioItems.length > 0) {
      const targetUrl = tabAudioUrl || tabAudioItems[0].url;
      dispatchDownload({
        url: targetUrl,
        audioUrl: targetUrl,
        filename: `${base}.${fmt}`,
        audioOnly: true,
        audioFormat: fmt,
        audioBitrate: '320'
      });
    } else if (tabMedia.length > 0) {
      dispatchDownload({
        url: tabMedia[0].url,
        audioUrl: tabMedia[0].audioUrl || '',
        filename: `${base}.${fmt}`,
        audioOnly: true,
        audioFormat: fmt,
        audioBitrate: '320'
      });
    }
  });

  btnTest.addEventListener('click', checkConnection);
  checkConnection();
});
