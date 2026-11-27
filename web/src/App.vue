<script setup>
import { computed, nextTick, onBeforeUnmount, onMounted, ref } from 'vue'

const videos = ref([])
const selectedId = ref('')
const selected = computed(() => videos.value.find(video => video.id === selectedId.value))
const file = ref(null)
const fileInput = ref(null)
const loading = ref(true)
const uploading = ref(false)
const deleting = ref('')
const error = ref('')
const listError = ref('')
const playbackError = ref('')
const textQuery = ref('')
const imageQuery = ref(null)
const results = ref([])
const searching = ref(false)
const searched = ref(false)
const searchError = ref('')
const openingError = ref('')
const videoElement = ref(null)
const brokenCovers = ref(new Set())
const analysisLabels = { analyzing: '分析中', completed: '已完成', failed: '分析失败' }
let pollTimer
let listRequest
let searchRequest
let openRequest
let pendingSeek
let disposed = false
const removedIds = new Set()

async function apiRequest(path, options) {
  const response = await fetch(path, options)
  if (!response.ok) {
    const body = await response.json().catch(() => ({}))
    const message = response.status === 413 ? '请求内容超出大小限制' : `请求失败（HTTP ${response.status}）`
    throw Object.assign(new Error(body.message || message), { status: response.status })
  }
  return response.status === 204 ? undefined : response.json()
}

function request(path = '', options) {
  return apiRequest('/api/videos' + path, options)
}

function select(id) {
  openRequest?.abort()
  pendingSeek = null
  openingError.value = ''
  if (selectedId.value !== id) playbackError.value = ''
  selectedId.value = id
}

function forgetResults(id) {
  removedIds.add(id)
  results.value = results.value.filter(match => match.video_id !== id)
}

async function runSearch(modality, body, contentType) {
  if (searching.value) return
  const controller = new AbortController()
  searchRequest = controller
  searching.value = true
  searched.value = false
  searchError.value = ''
  openingError.value = ''
  results.value = []
  try {
    const response = await apiRequest('/api/search/' + modality, {
      method: 'POST',
      headers: { 'Content-Type': contentType },
      body,
      signal: controller.signal,
    })
    if (controller.signal.aborted) return
    results.value = response.results.filter(match => !removedIds.has(match.video_id))
    searched.value = true
  } catch (failure) {
    if (!controller.signal.aborted) searchError.value = failure.message
  } finally {
    if (!controller.signal.aborted) searching.value = false
  }
}

function searchText() {
  if (textQuery.value.trim())
    return runSearch('text', JSON.stringify({ query: textQuery.value }), 'application/json')
}

function searchImage() {
  const image = imageQuery.value
  if (!image || searching.value) return
  const type = image.type || (/\.png$/i.test(image.name) ? 'image/png' :
    /\.jpe?g$/i.test(image.name) ? 'image/jpeg' : '')
  if (type !== 'image/jpeg' && type !== 'image/png') {
    searchError.value = '请选择 JPEG 或 PNG 图片。'
    return
  }
  if (image.size > 5 * 1024 * 1024) {
    searchError.value = '查询图片最多 5 MiB。'
    return
  }
  return runSearch('image', image, type)
}

function seekIfReady(element = videoElement.value) {
  const target = pendingSeek
  if (!target || !element || element !== videoElement.value || element.readyState < 1 ||
      element.dataset.videoId !== target.id || selectedId.value !== target.id) return
  element.currentTime = target.timestamp / 1000
  pendingSeek = null
  element.play().catch(() => {})
}

async function openMatch(match) {
  openRequest?.abort()
  pendingSeek = null
  openingError.value = ''
  const controller = new AbortController()
  openRequest = controller
  const id = match.video_id
  try {
    const video = await request('/' + id, { signal: controller.signal })
    if (controller.signal.aborted) return
    if (removedIds.has(id) || video.analysis_status !== 'completed') {
      forgetResults(id)
      openingError.value = '这个视频或搜索结果已不可用。'
      return
    }
    if (!videos.value.some(item => item.id === id)) videos.value = [video, ...videos.value]
    if (selectedId.value !== id) playbackError.value = ''
    selectedId.value = id
    pendingSeek = { id, timestamp: match.timestamp_ms }
    await nextTick()
    if (!controller.signal.aborted) seekIfReady()
  } catch (failure) {
    if (controller.signal.aborted) return
    if (failure.status === 404) forgetResults(id)
    openingError.value = failure.status === 404 ? '这个视频已不可用。' : failure.message
  }
}

async function refresh() {
  clearTimeout(pollTimer)
  listRequest?.abort()
  if (disposed) return
  const controller = new AbortController()
  listRequest = controller
  try {
    const listing = await request('', { signal: controller.signal })
    if (controller.signal.aborted) return
    videos.value = listing
    listError.value = ''
    if (selectedId.value && !selected.value) select('')
    return true
  } catch (failure) {
    if (!controller.signal.aborted) listError.value = `列表加载失败：${failure.message}`
  } finally {
    if (!controller.signal.aborted) {
      loading.value = false
      if (videos.value.some(video => video.analysis_status === 'analyzing')) {
        pollTimer = setTimeout(refresh, 2000)
      }
    }
  }
}

async function upload() {
  if (!file.value || uploading.value) return
  const form = new FormData()
  form.append('file', file.value)
  uploading.value = true
  error.value = ''
  try {
    const video = await request('', { method: 'POST', body: form })
    videos.value = [video, ...videos.value.filter(item => item.id !== video.id)]
    select(video.id)
    file.value = null
    fileInput.value.value = ''
    await refresh()
  } catch (failure) {
    error.value = `上传失败：${failure.message}`
  } finally {
    uploading.value = false
  }
}

async function remove(video) {
  if (deleting.value || !window.confirm(`删除「${video.name}」？`)) return
  deleting.value = video.id
  error.value = ''
  try {
    await request('/' + video.id, { method: 'DELETE' })
    forgetResults(video.id)
    videos.value = videos.value.filter(item => item.id !== video.id)
    if (selectedId.value === video.id) select('')
  } catch (failure) {
    error.value = failure.message
  } finally {
    if (await refresh() && !videos.value.some(item => item.id === video.id)) forgetResults(video.id)
    deleting.value = ''
  }
}

function duration(ms) {
  if (ms < 1000) return `${ms} ms`
  const total = Math.floor(ms / 1000)
  const s = String(total % 60).padStart(2, '0')
  const m = String(Math.floor(total / 60) % 60).padStart(2, '0')
  const h = Math.floor(total / 3600)
  return h ? `${h}:${m}:${s}` : `${m}:${s}`
}

function size(bytes) {
  if (bytes >= 1048576) return `${(bytes / 1048576).toFixed(2)} MiB`
  if (bytes >= 1024) return `${(bytes / 1024).toFixed(1)} KiB`
  return `${bytes} B`
}

onMounted(refresh)
onBeforeUnmount(() => {
  disposed = true
  clearTimeout(pollTimer)
  listRequest?.abort()
  searchRequest?.abort()
  openRequest?.abort()
})
</script>

<template>
  <header class="top">
    <div class="wrap brand"><span class="mark" aria-hidden="true">▶</span> ClipSearch</div>
  </header>
  <main class="wrap">
    <section class="heading" aria-labelledby="library">
      <div>
        <h1 id="library">视频库</h1>
        <p>上传 MP4 视频，在浏览器中播放。</p>
      </div>
      <form class="upload" @submit.prevent="upload">
        <label class="file">
          <span class="visually-hidden">选择 MP4 文件</span>
          <input ref="fileInput" type="file" name="file" accept=".mp4,video/mp4" :disabled="uploading"
            @change="file = $event.target.files[0] ?? null">
        </label>
        <button class="primary" :disabled="!file || uploading">{{ uploading ? '上传中…' : '上传视频' }}</button>
      </form>
    </section>

    <p v-if="error" class="error" role="alert">{{ error }}</p>
    <p v-if="listError" class="error" role="alert">{{ listError }}</p>
    <p v-if="uploading" class="notice" role="status">正在上传和检查视频，请稍候。</p>

    <section class="search-panel" aria-labelledby="search-heading">
      <h2 id="search-heading">搜索视频画面</h2>
      <form class="search-form" @submit.prevent="searchText">
        <label class="visually-hidden" for="text-query">描述想找的画面</label>
        <input id="text-query" v-model="textQuery" type="search" placeholder="例如：雪山下的湖泊"
          :disabled="searching">
        <button class="primary" :disabled="searching || !textQuery.trim()">文字搜索</button>
      </form>
      <form class="search-form image-search" @submit.prevent="searchImage">
        <label class="file">
          <span class="visually-hidden">选择 JPEG 或 PNG 查询图</span>
          <input type="file" accept="image/jpeg,image/png,.jpg,.jpeg,.png" :disabled="searching"
            @change="imageQuery = $event.target.files[0] ?? null">
        </label>
        <button class="primary" :disabled="searching || !imageQuery">图片搜索</button>
      </form>
      <p v-if="searching" role="status" class="notice">正在搜索…</p>
      <p v-if="searchError" role="alert" class="error">{{ searchError }}</p>
      <p v-if="openingError" role="alert" class="error">{{ openingError }}</p>
    </section>

    <section v-if="selected" class="player" aria-label="视频播放器">
      <div class="player-heading">
        <h2>{{ selected.name }}</h2>
        <button class="quiet" @click="select('')">关闭播放器</button>
      </div>
      <video :key="selected.id" ref="videoElement" :data-video-id="selected.id"
        controls preload="metadata" playsinline
        :src="`/api/videos/${selected.id}/stream`"
        @loadedmetadata="seekIfReady($event.currentTarget)"
        @error="playbackError = '视频无法播放，请重新打开或刷新后重试。'"></video>
      <p v-if="playbackError" class="error" role="alert">{{ playbackError }}</p>
    </section>

    <p v-if="searched && !results.length" class="empty" role="status">没有匹配的画面。</p>
    <ul v-if="results.length" class="search-results" aria-label="搜索结果">
      <li v-for="match in results" :key="`${match.video_id}:${match.frame_index}`">
        <button class="result" @click="openMatch(match)">
          <img :src="match.thumbnail_url" alt="" loading="lazy">
          <span class="result-info">
            <strong>{{ match.video_name }}</strong>
            <span>{{ duration(match.timestamp_ms) }} · 相似度 {{ match.score.toFixed(3) }}</span>
          </span>
        </button>
      </li>
    </ul>

    <div v-if="loading && !videos.length" class="empty" role="status">正在加载视频…</div>
    <div v-else-if="!videos.length && !listError" class="empty">视频库为空。选择 MP4 文件开始上传。</div>
    <ul v-else-if="videos.length" class="library" aria-label="视频列表">
      <li v-for="video in videos" :key="video.id" :class="{ active: selectedId === video.id }">
        <button class="video-button" :aria-pressed="selectedId === video.id" @click="select(video.id)">
          <span class="cover" aria-hidden="true">
            <img v-if="video.cover_url && !brokenCovers.has(video.id)" :src="video.cover_url"
              loading="lazy" alt="" @error="brokenCovers.add(video.id)">
            <span v-else>▶</span>
          </span>
          <span class="video-info">
            <strong>{{ video.name }}</strong>
            <span>{{ duration(video.duration_ms) }} · {{ size(video.size_bytes) }}</span>
            <span v-if="analysisLabels[video.analysis_status]" :class="['analysis-status', video.analysis_status]">
              {{ analysisLabels[video.analysis_status] }}
            </span>
          </span>
        </button>
        <button class="remove" :aria-label="`删除 ${video.name}`" :disabled="!!deleting" @click="remove(video)">
          {{ deleting === video.id ? '删除中…' : '删除' }}
        </button>
      </li>
    </ul>
  </main>
</template>
