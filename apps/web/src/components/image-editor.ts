// Gallery photo editor: rotate in quarter-turns and drag-crop on a canvas.
// The transform runs server-side (POST /nodes/{id}/transform) and commits as
// a new version; the client only previews what the server will compute —
// rotate, then crop in the final image's coordinates.

import { api, getToken, type NodeInfo } from '../api';
import { h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

interface CropRect {
  x: number;
  y: number;
  w: number;
  h: number;
}

// Rotating the whole image maps the crop rect with it, so a selection stays
// on the same picture region across turns. Matches the server's rearrange:
// CW carries src columns to dst rows, CCW the reverse.
function rotateCrop(crop: CropRect, turns: number, w: number, hgt: number): CropRect {
  if (turns % 4 === 2) {
    return { x: w - crop.x - crop.w, y: hgt - crop.y - crop.h, w: crop.w, h: crop.h };
  }
  // one quarter CW or CCW swaps the axes
  const along = turns % 4 === 1 ? hgt - crop.y - crop.h : crop.y;
  const across = turns % 4 === 1 ? crop.x : w - crop.x - crop.w;
  return { x: along, y: across, w: crop.h, h: crop.w };
}

export function openImageEditor(
  node: NodeInfo,
  onSaved: (updated: NodeInfo) => Promise<void> | void,
): void {
  const stage = h('div', { class: 'image-editor-stage' });
  const meta = h('div', { class: 'image-editor-meta p-muted' });
  const canvas = h('canvas', { class: 'image-editor-canvas' }) as HTMLCanvasElement;
  const ctx = canvas.getContext('2d');
  let bitmap: ImageBitmap | null = null;
  let previewScale = 1;
  let turns = 0;
  let crop: CropRect | null = null;
  let drag: { mode: 'draw' | 'move'; startX: number; startY: number; orig: CropRect } | null =
    null;
  let saving = false;

  // The preview canvas is capped at 4096 on the long edge — some browsers
  // cap canvas size far below panorama resolutions. Crop coordinates live
  // in preview space and scale back to full resolution on save.
  const previewDims = (): { w: number; h: number } => {
    if (!bitmap) return { w: 0, h: 0 };
    return {
      w: Math.max(1, Math.round(bitmap.width * previewScale)),
      h: Math.max(1, Math.round(bitmap.height * previewScale)),
    };
  };
  // What a save will produce: the full-resolution image after the turns.
  const fullDims = (): { w: number; h: number } => {
    if (!bitmap) return { w: 0, h: 0 };
    return turns % 2 === 1
      ? { w: bitmap.height, h: bitmap.width }
      : { w: bitmap.width, h: bitmap.height };
  };

  const dims = (): { w: number; h: number } => {
    if (!bitmap) return { w: 0, h: 0 };
    const p = previewDims();
    return turns % 2 === 1 ? { w: p.h, h: p.w } : { w: p.w, h: p.h };
  };

  const render = (): void => {
    if (!bitmap || !ctx) return;
    const { w, h: hgt } = dims();
    canvas.width = w;
    canvas.height = hgt;
    ctx.fillStyle = '#000';
    ctx.fillRect(0, 0, w, hgt);
    ctx.save();
    // Translate by the DESTINATION canvas size: after a quarter turn the
    // canvas dims are the swapped source dims, so the pivot lands the bitmap
    // exactly on the canvas.
    if (turns === 1) {
      ctx.translate(canvas.width, 0);
      ctx.rotate(Math.PI / 2);
    } else if (turns === 2) {
      ctx.translate(canvas.width, canvas.height);
      ctx.rotate(Math.PI);
    } else if (turns === 3) {
      ctx.translate(0, canvas.height);
      ctx.rotate(-Math.PI / 2);
    }
    const p = previewDims();
    ctx.drawImage(bitmap, 0, 0, p.w, p.h);
    ctx.restore();
    // Caption under the image: the math as it stands now — full-resolution
    // dims after the turns, then the crop's output size.
    const full = fullDims();
    meta.textContent = crop
      ? `${full.w} × ${full.h} → ${Math.round(crop.w / previewScale)} × ${Math.round(
          crop.h / previewScale)}`
      : `${full.w} × ${full.h}`;
    if (crop) {
      // dim everything outside the selection, then frame it
      ctx.fillStyle = 'rgba(0, 0, 0, 0.55)';
      ctx.fillRect(0, 0, w, crop.y);
      ctx.fillRect(0, crop.y + crop.h, w, hgt - crop.y - crop.h);
      ctx.fillRect(0, crop.y, crop.x, crop.h);
      ctx.fillRect(crop.x + crop.w, crop.y, w - crop.x - crop.w, crop.h);
      ctx.strokeStyle = '#fff';
      ctx.lineWidth = Math.max(2, Math.round(w / canvas.getBoundingClientRect().width));
      ctx.strokeRect(crop.x + 1, crop.y + 1, crop.w - 2, crop.h - 2);
    }
  };

  const setTurns = (next: number): void => {
    if (!bitmap) return;
    if (crop) {
      crop = rotateCrop(crop, ((next - turns) % 4 + 4) % 4, dims().w, dims().h);
    }
    turns = ((next % 4) + 4) % 4;
    markDirty();
    render();
  };

  // Maximal centered rectangle of the given aspect (w/h) inside the image.
  const fitRatio = (ratio: number): CropRect => {
    const { w, h: hgt } = dims();
    let w2 = w;
    let h2 = Math.round(w / ratio);
    if (h2 > hgt) {
      h2 = hgt;
      w2 = Math.round(hgt * ratio);
    }
    return {
      x: Math.round((w - w2) / 2),
      y: Math.round((hgt - h2) / 2),
      w: w2,
      h: h2,
    };
  };

  const canvasPoint = (ev: PointerEvent): { x: number; y: number } => {
    const r = canvas.getBoundingClientRect();
    const { w, h: hgt } = dims();
    const x = Math.round((ev.clientX - r.left) * (w / Math.max(r.width, 1)));
    const y = Math.round((ev.clientY - r.top) * (hgt / Math.max(r.height, 1)));
    return { x: Math.min(Math.max(x, 0), w - 1), y: Math.min(Math.max(y, 0), hgt - 1) };
  };

  const inCrop = (p: { x: number; y: number }): boolean =>
    crop != null && p.x >= crop.x && p.x < crop.x + crop.w && p.y >= crop.y && p.y < crop.y + crop.h;

  canvas.addEventListener('pointerdown', (ev: PointerEvent) => {
    if (!bitmap) return;
    const p = canvasPoint(ev);
    if (crop && inCrop(p)) {
      drag = { mode: 'move', startX: p.x, startY: p.y, orig: { ...crop } };
    } else {
      drag = { mode: 'draw', startX: p.x, startY: p.y, orig: crop ?? { x: 0, y: 0, w: 0, h: 0 } };
      crop = { x: p.x, y: p.y, w: 1, h: 1 };
    }
    canvas.setPointerCapture(ev.pointerId);
  });
  canvas.addEventListener('pointermove', (ev: PointerEvent) => {
    if (!drag || !bitmap) return;
    const p = canvasPoint(ev);
    if (drag.mode === 'move') {
      if (!crop) return;
      const { w, h: hgt } = dims();
      crop = {
        x: Math.min(Math.max(drag.orig.x + p.x - drag.startX, 0), w - drag.orig.w),
        y: Math.min(Math.max(drag.orig.y + p.y - drag.startY, 0), hgt - drag.orig.h),
        w: drag.orig.w,
        h: drag.orig.h,
      };
    } else {
      const x1 = Math.min(drag.startX, p.x);
      const y1 = Math.min(drag.startY, p.y);
      const x2 = Math.max(drag.startX, p.x);
      const y2 = Math.max(drag.startY, p.y);
      crop = { x: x1, y: y1, w: x2 - x1 + 1, h: y2 - y1 + 1 };
    }
    render();
  });
  canvas.addEventListener('pointerup', () => {
    if (!drag) return;
    // A click that never grew into a real selection restores what was there.
    if (drag.mode === 'draw' && crop && (crop.w < 8 || crop.h < 8)) {
      crop = drag.orig.w > 0 ? drag.orig : null;
    }
    drag = null;
    render();
  });

  const save = h('button', { class: 'btn primary', disabled: true }, 'Save');
  const markDirty = (): void => {
    save.disabled = saving || (turns === 0 && crop == null);
  };

  save.addEventListener('click', async () => {
    if (!bitmap || saving) return;
    saving = true;
    save.disabled = true;
    save.textContent = 'Saving…';
    const body: { rotate: number; crop?: CropRect | null } = { rotate: turns * 90 };
    if (crop) {
      // Preview-space crop, scaled back into full-resolution image coordinates.
      body.crop = {
        x: Math.round(crop.x / previewScale),
        y: Math.round(crop.y / previewScale),
        w: Math.round(crop.w / previewScale),
        h: Math.round(crop.h / previewScale),
      };
    }
    try {
      const updated = await api.transformImage(node.id, body);
      toast('Photo saved', 'success');
      closeEditor();
      await onSaved(updated);
    } catch (err) {
      toast((err as Error).message, 'error');
    } finally {
      saving = false;
      markDirty();
      save.textContent = 'Save';
    }
  });

  const close = h('button', { class: 'lightbox-close', title: 'Close' }, icon('close'));
  const closeEditor = (): void => {
    overlay.remove();
    document.removeEventListener('keydown', onKey);
  };
  close.addEventListener('click', closeEditor);

  const onKey = (ev: KeyboardEvent): void => {
    if (ev.key === 'Escape') closeEditor();
  };
  document.addEventListener('keydown', onKey);

  const rotateLeft = h('button', { class: 'btn soft', title: 'Rotate left' },
    icon('rotateCcw'), 'Rotate left');
  rotateLeft.addEventListener('click', () => setTurns(turns + 3));
  const rotateRight = h('button', { class: 'btn soft', title: 'Rotate right' },
    icon('rotateCw'), 'Rotate right');
  rotateRight.addEventListener('click', () => setTurns(turns + 1));
  const preset = (label: string, ratio: number | null): HTMLElement => {
    const btn = h('button', { class: 'btn soft' }, label);
    btn.addEventListener('click', () => {
      if (!bitmap) return;
      crop = ratio == null ? null : fitRatio(ratio);
      markDirty();
      render();
    });
    return btn;
  };

  const overlay = h('div', { class: 'image-editor' },
    close,
    stage,
    meta,
    h('div', { class: 'image-editor-tools' },
      rotateLeft, rotateRight,
      h('span', { class: 'image-editor-sep' }),
      preset('Full', null), preset('1:1', 1), preset('4:3', 4 / 3), preset('16:9', 16 / 9)),
    h('div', { class: 'image-editor-foot' },
      h('button', { class: 'btn ghost', onClick: closeEditor }, 'Cancel'),
      save));
  // No backdrop-click close: a stray click on the dark margin must not throw
  // away an unsaved rotation or crop — the ✕ and Cancel buttons are the exits.

  stage.append(h('span', { class: 'p-muted' }, 'Loading…'));
  document.body.append(overlay);
  fetch(`/api/v1/nodes/${node.id}/content?token=${encodeURIComponent(getToken())}`)
    .then((res) => {
      if (!res.ok) throw new Error('Could not load the photo');
      return res.blob();
    })
    .then((blob) => createImageBitmap(blob, { imageOrientation: 'from-image' }))
    .then((bm) => {
      if (!overlay.isConnected) {
        bm.close();
        return;
      }
      bitmap = bm;
      previewScale = Math.min(1, 4096 / Math.max(bm.width, bm.height));
      stage.replaceChildren(canvas);
      render();
    })
    .catch((err: unknown) => {
      toast((err as Error).message, 'error');
      closeEditor();
    });
}
