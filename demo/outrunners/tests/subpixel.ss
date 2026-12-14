(include "../src/roms.ss")
(include "../src/course.ss")
(include "../src/surface.ss")
(include "../src/tiles.ss")
(include "../src/video.ss")
(set! color-grade? #f)

(define roms (load-roms (ref argv 0) (ref argv 1)))
(define art (read-race-art roms))
(define view (make-race-view art 0))
(define layer (ref view 'sprites))
(define ram (ref (ref layer 'art) 'ram))
(define palette (make-vector 16384 0))
(define road (make-vector (* native-raster-width raster-height) #f))
(define background (make-vector (* native-raster-width raster-height) #f))

;; Set up simple palette entries (RGB555: R in bits 0..4, G in 5..9, B in 10..14):
;; 1 = pure red (31, 0, 0) = 31
;; 2 = pure green (0, 31, 0) = 992
;; 3 = pure white (31, 31, 31) = 32767
;; 4 = mid gray (16, 16, 16) = 16 + 512 + 16384 = 16912
(setf! palette 1 31)
(setf! palette 2 992)
(setf! palette 3 32767)
(setf! palette 4 16912)

;; Local 4bpp RAM sprite at address 0:
;; flags = 1024 (local) + 256 (no marker) + 2 (left align) + 8 (top align) = 1290
;; size = 256 * 1 (1 line) + 2 * 1 (stride=1 word = 8 pens) = 258
;; Fill word 0 (4 bytes) with pen 1 (0x11) for all 8 pens.
(define (write-solid-4bpp! addr pen)
  (let ((byte (+ (* pen 16) pen)) (base (* addr 4)))
    (setf! ram base byte)
    (setf! ram (+ base 1) byte)
    (setf! ram (+ base 2) byte)
    (setf! ram (+ base 3) byte)))

(write-solid-4bpp! 0 1)
(write-solid-4bpp! 1 2)

;; 1. Overlapping sprite edges:
;; Sprite A (red, pen 1) at x=10.0, y=10.0, width=4.0, height=1.0 (depth 100)
;; Sprite B (green, pen 2) at x=11.5, y=10.0, width=4.0, height=1.0 (depth 200)
;; At pixel (11, 10): Sprite A covers 100%, then Sprite B covers 50% (right half).
;; Linear blend of 50% red (31*8=248) + 50% green (31*8=248):
;; In linear light, 0.5 * (248/255)^2.2 -> sRGB ~(0.5^(1/2.2) * 248) ≈ 181.
(clear-sprite-layer! layer)
(let ((part-a (SpritePart 1290 258 0 0 1 8 0 0 0))
      (part-b (SpritePart 1290 258 1 0 1 8 0 0 0)))
  (queue-sprite-group! layer 100 1
    (lambda (draw i) (set-sprite-subpixel-rectangle! draw part-a 0 10.0 10.0 4.0 1.0)))
  (queue-sprite-group! layer 200 1
    (lambda (draw i) (set-sprite-subpixel-rectangle! draw part-b 0 11.5 10.0 4.0 1.0))))

(let* ((frame (compose-layers-with-sprites! view palette road background 4 2))
       (pixels (ref frame 'pixels))
       (full-red (* (+ (* 10 native-raster-width) 10) 4))
       (blended (* (+ (* 10 native-raster-width) 11) 4))
       (full-green (* (+ (* 10 native-raster-width) 12) 4)))
  ;; Pixel (10, 10): 100% red -> exact RGB555 lookup (248, 0, 0).
  ($check (= 248 (ref pixels full-red)))
  ($check (= 0 (ref pixels (+ full-red 1))))
  ($check (= 0 (ref pixels (+ full-red 2))))
  ;; Pixel (11, 10): 50% red + 50% green in linear light -> (~181, ~181, 0).
  ($check (<= 179 (ref pixels blended) 183))
  ($check (<= 179 (ref pixels (+ blended 1)) 183))
  ($check (= 0 (ref pixels (+ blended 2))))
  ;; Pixel (12, 10): 100% green -> exact RGB555 lookup (0, 248, 0).
  ($check (= 0 (ref pixels full-green)))
  ($check (= 248 (ref pixels (+ full-green 1))))
  ($check (= 0 (ref pixels (+ full-green 2)))))

;; 2. Partial shadow over road + tile priority:
;; Put white road (palette 3) at (20, 20) and (21, 20).
;; Shadow sprite (flags = 1290 + 2048 = 3338) at x=20.5, y=20.0, width=2.0, height=1.0.
;; First with road-priority = 1 (sprite wins): (20, 20) is 50% shadowed, (21, 20) is 100% shadowed.
(setf! road (+ (* 20 native-raster-width) 20) 3)
(setf! road (+ (* 20 native-raster-width) 21) 3)
(clear-sprite-layer! layer)
(let ((shadow-part (SpritePart (+ 1290 2048) 258 0 0 1 8 0 0 0)))
  (queue-sprite-group! layer 100 1
    (lambda (draw i) (set-sprite-subpixel-rectangle! draw shadow-part 0 20.5 20.0 2.0 1.0))))

(let* ((frame (compose-layers-with-sprites! view palette road background 1 1))
       (pixels (ref frame 'pixels))
       (half-sh (* (+ (* 20 native-raster-width) 20) 4))
       (full-sh (* (+ (* 20 native-raster-width) 21) 4)))
  ;; Half shadow is darker than full white (248) and brighter than full shadow (~124).
  ($check (< 150 (ref pixels half-sh) 230))
  ($check (< 115 (ref pixels full-sh) 135)))

;; Now with road-priority = 15 (road wins over sprite): neither pixel is darkened.
(let* ((frame (compose-layers-with-sprites! view palette road background 15 1))
       (pixels (ref frame 'pixels))
       (half-sh (* (+ (* 20 native-raster-width) 20) 4))
       (full-sh (* (+ (* 20 native-raster-width) 21) 4)))
  ($check (= 248 (ref pixels half-sh)))
  ($check (= 248 (ref pixels full-sh))))

;; 3. Shrinking (> 2x2 texels per destination pixel):
;; 1-line, 8-texel sprite alternating red (pen 1) and green (pen 2) across all 8 texels,
;; shrunk to width=1.0, height=1.0 at (30.0, 30.0).
;; Analytical coverage averages all 8 texels (4 red + 4 green) -> 50% red + 50% green in linear light.
(let ((base (* 2 4)))
  (setf! ram base 18)        ; pens 1, 2
  (setf! ram (+ base 1) 18)  ; pens 1, 2
  (setf! ram (+ base 2) 18)  ; pens 1, 2
  (setf! ram (+ base 3) 18)) ; pens 1, 2
(clear-sprite-layer! layer)
(let ((stripe-part (SpritePart 1290 258 2 0 1 8 0 0 0)))
  (queue-sprite-group! layer 100 1
    (lambda (draw i) (set-sprite-subpixel-rectangle! draw stripe-part 0 30.0 30.0 1.0 1.0))))

(let* ((frame (compose-layers-with-sprites! view palette road background 1 1))
       (pixels (ref frame 'pixels))
       (shrunk (* (+ (* 30 native-raster-width) 30) 4)))
  ($check (<= 179 (ref pixels shrunk) 183))
  ($check (<= 179 (ref pixels (+ shrunk 1)) 183))
  ($check (= 0 (ref pixels (+ shrunk 2)))))
