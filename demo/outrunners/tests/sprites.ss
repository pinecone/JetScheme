(include "../src/roms.ss")
(include "../src/sprites.ss")

(define roms (load-roms (ref argv 0) (ref argv 1)))
(define program (ref roms 'program))
(define art (make-sprite-art roms))
(define layer (make-sprite-layer art))
(define pixels (ref layer 'pixels))
(define solid (read-sprite-frame roms 0 0))
(define graphic (read-sprite-frame roms 1 0))
(define palette (sprite-palette-list program 0))
(define alternate (sprite-palette-list program 1))

;; Adjacent entries cross from the shared data ROM into the Japanese program.
($check (= 3 (vector-length (read-sprite-frame roms 323 0))))
($check (= -92 (ref (ref (read-sprite-frame roms 323 0) 0) 'x)))
($check (= -90 (ref (ref (read-sprite-frame roms 324 0) 0) 'x)))
($check (= 2 (ref (ref graphic 0) 'bank)))
($check (= 517510 (ref (ref graphic 0) 'address)))
($check (= 2050 (ref (ref graphic 0) 'size)))

;; Bank 2, word 0x7e586: f5 55 55 0f. Both edge markers and pen zero
;; leave the destination unchanged. The jump sets the origin to (160,222).
($check (queue-sprite! layer 400 graphic palette 0 0 256))
(draw-sprite-layer! layer)
($check (= 65535 (ref pixels 68957)))
($check (= 38597 (ref pixels 68958)))
($check (= 65535 (ref pixels 68963)))
($check (= 65535 (ref pixels 68964)))
($check (= 10 (sprite-priority program (ref pixels 68958))))
($check (= 1733 (sprite-color-index (ref pixels 68958))))
($check (not (sprite-color-index 65535)))
($check (not (sprite-color-index 4094)))

;; Same depth: the older group draws last. Across buckets the larger
;; index draws last, even when the earlier pixel's mixer priority is higher.
(clear-sprite-layer! layer)
($check (queue-sprite! layer 1 solid palette 0 0 256))
($check (queue-sprite! layer 1 solid alternate 0 0 256))
(draw-sprite-layer! layer)
($check (= 38593 (ref pixels 70237)))
(clear-sprite-layer! layer)
($check (queue-sprite! layer 1 solid alternate 0 0 256))
($check (queue-sprite! layer 2 solid palette 0 0 256))
(draw-sprite-layer! layer)
($check (= 38593 (ref pixels 70237)))
($check (= 65535 (ref pixels 68958)))

;; A skipped end marker must still stop a downscaled line. The following
;; word is nonzero, so sampling only visible source pens would leak it.
(let ((ram (ref art 'ram)))
  (setf! ram 0 18)
  (setf! ram 1 52)
  (setf! ram 2 86)
  (setf! ram 3 127)
  (setf! ram 4 136))
(clear-sprite-layer! layer)
(draw-sprite! layer (SpriteDraw (SpritePart 1034 260 0 0 1 16 0 0 0) 0 0 0 8 1 #f))
($check (= 32769 (ref pixels 0)))
($check (= 32775 (ref pixels 3)))
($check (= 65535 (ref pixels 4)))

;; A clip follows newer draws at its own depth and survives the jump
;; to the next bucket. Its bottom is inclusive, and (0,0) is excluded.
(clear-sprite-layer! layer)
(let ((part (SpritePart 1034 260 0 0 1 16 0 0 0)))
  (define (line depth x y)
    (queue-sprite-group! layer depth 1
      (lambda (draw index) (set-sprite-rectangle! draw part 0 x y 8 1))))
  ($check (queue-sprite-clip! layer 3 1))
  ($check (queue-sprite-clip! layer 10 223))
  ($check (line 4 0 0))
  ($check (line 5 0 1))
  ($check (line 10 0 2))
  ($check (line 11 8 2))
  (draw-sprite-layer! layer)
  ($check (= 65535 (ref pixels 0)))
  ($check (= 32771 (ref pixels 1)))
  ($check (= 32769 (ref pixels 320)))
  ($check (= 65535 (ref pixels 640)))
  ($check (= 32769 (ref pixels 648))))

;; Eight-bit indirect color uses the upper nibble to select the table
;; entry, retaining the lower nibble. Flip horizontally before clipping.
(clear-sprite-layer! layer)
(draw-sprite! layer (SpriteDraw (SpritePart 9802 257 0 0 1 4 0 0 0) 256 -1 0 4 1 #f))
($check (= 36870 (ref pixels 0)))
($check (= 36868 (ref pixels 1)))
($check (= 36866 (ref pixels 2)))
($check (= 65535 (ref pixels 3)))
