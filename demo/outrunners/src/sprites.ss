;; 0x9f0a and 0xf8e5: frame parts select graphics independently of the
;; palette list. Descriptor indices are in four-byte units, not records.
(define SpritePart (struct 'SpritePart '(flags size address bank height width y x descriptor)))

(define (sprite-part data flags descriptor y x)
  (let* ((shape (+ 142196 (* 4 descriptor)))
         (high (rom-u16 data (+ shape 6))) (bank (rom-u16 data (+ shape 10))))
    (SpritePart flags (rom-u16 data shape)
                (+ (rom-u16 data (+ shape 2)) (* 16 (bitwise-and high 61440)))
                (+ (quotient (bitwise-and bank 8192) 8192)
                   (quotient (bitwise-and bank 32768) 16384))
                (rom-u16 data (+ shape 4)) (rom-u16 data (+ shape 8)) y x descriptor)))

(define (read-sprite-frame roms number frame)
  (unless (and (integer? number) (<= 0 number) (< number 3652)
               (integer? frame) (>= frame 0))
    (error "Invalid OutRunners sprite selection"))
  (let* ((program (ref roms 'program)) (data (ref roms 'data))
         (address (rom-u32 program (+ 213304 (* 4 number))))
         (base (if (< address 1048576) 0 1048576))
         (source (if (zero? base) program data))
         (record (- address base)))
    ;; Both ROMs contain frame lists. The second header word is not a
    ;; reliable bound: list 3585 has eight pointers but a header of 13.
    (define (frame-address)
      (let loop ((index 0))
        (let ((pointer (rom-u32 source (+ record 4 (* 4 index)))))
          (cond ((or (zero? pointer) (= pointer 4294967295))
                 (error "Invalid OutRunners sprite frame"))
                ((= index frame) (- pointer base))
                (else (loop (+ index 1)))))))
    (let* ((start (frame-address))
           (count (rom-u16 source start)) (parts (make-vector count #f)))
      (let loop ((index 0))
        (when (< index count)
          (let ((entry (+ start 2 (* 8 index))))
            (setf! parts index
                   (sprite-part data (rom-u16 source entry) (rom-u16 source (+ entry 2))
                                (signed-half (rom-u16 source (+ entry 4)))
                                (signed-half (rom-u16 source (+ entry 6))))))
          (loop (+ index 1))))
      parts)))

;; Only for lists whose header count matches the pointers and whose
;; terminator repeats from frame zero (0xf579).
(define (looping-sprite-frame roms number ticks)
  (let* ((address (rom-u32 (ref roms 'program) (+ 213304 (* number 4))))
         (source (ref roms (if (< address 1048576) 'program 'data)))
         (offset (modulo address 1048576)) (delay (ref source offset)))
    (if (zero? delay) 0 (modulo (quotient ticks delay) (rom-u16 source (+ offset 2))))))

(define (sprite-palette-list program number)
  (rom-u32 program (+ 207780 (* number 4))))

;; 0x10ba2 initializes RAM graphics and the indirect color tables. ROM
;; banks are four MiB each, two per interleaved bytevector in RomSet.
(define SpriteArt (struct 'SpriteArt '(program banks ram)))
(define (make-sprite-art roms)
  (let ((program (ref roms 'program)) (data (ref roms 'data)) (ram (make-bytevector 131072 0)))
    (define (upload! source start end dest)
      (let loop ((index start) (offset dest))
        (when (< index end)
          (setf! ram offset (ref source index))
          (loop (+ index 1) (+ offset 1)))))
    (upload! data 141692 142172 65536)
    (upload! data 28704 37920 4096)
    (upload! program 69296 69680 13312)
    (SpriteArt program (ref roms 'sprites) ram)))

;; A group is contiguous in sprite RAM. Its final jump links to the old
;; head of the depth bucket. Parts within one group retain emission order.
(define SpriteDraw (struct 'SpriteDraw '(part palette x y width height next center-only? subpixel? alpha)))
(define SpriteLayer (struct 'SpriteLayer '(art buckets draws used pixels bottom viewport row-buffer)))

(define (make-sprite-layer art)
  (make-sprite-layer-in art native-viewport))

(define (make-sprite-layer-in art viewport)
  (let ((draws (make-vector 2048 #f)))
    (let loop ((index 0))
      (when (< index 2048)
        (setf! draws index (SpriteDraw #f 0 0 0 0 0 #f #f #f 1.0))
        (loop (+ index 1))))
    ;; 0x9da3 links rejected local cars at 448, beyond the 416 scanned heads.
    (SpriteLayer art (make-vector 449 #f) draws 0
                 (make-vector (* (ref viewport 'width) raster-height) 65535) #f viewport
                 (make-vector 512 #f))))

(define (clear-sprite-layer! layer)
  (define (fill! items value)
    (let loop ((index 0))
      (when (< index (vector-length items))
        (setf! items index value)
        (loop (+ index 1)))))
  (fill! (ref layer 'buckets) #f)
  (fill! (ref layer 'pixels) 65535)
  (setf! layer 'bottom #f)
  (setf! layer 'used 0))

;; The writer supplies 8.8 scale. Screen routing is represented by the
;; destination layer, not mixed into the width's ten significant bits.
(define (set-sprite-rectangle! draw part palette x y width height)
  (setf! draw 'part part)
  (setf! draw 'center-only? #f)
  (setf! draw 'subpixel? #f)
  (setf! draw 'alpha 1.0)
  (setf! draw 'palette palette)
  (setf! draw 'x x)
  (setf! draw 'y y)
  (setf! draw 'width (bitwise-and width 1023))
  (setf! draw 'height (bitwise-and height 1023)))

(define (set-sprite-subpixel-rectangle! draw part palette x y width height)
  (setf! draw 'part part)
  (setf! draw 'center-only? #f)
  (setf! draw 'subpixel? #t)
  (setf! draw 'alpha 1.0)
  (setf! draw 'palette palette)
  (setf! draw 'x x)
  (setf! draw 'y y)
  (setf! draw 'width (max 0.0 (min 1023.0 width)))
  (setf! draw 'height (max 0.0 (min 1023.0 height))))

(define (set-sprite-draw! draw part palette x y scale)
  (define (scaled value) (floor (/ (* scale value) 256)))
  (set-sprite-rectangle! draw part palette (+ x (scaled (ref part 'x))) (+ y (scaled (ref part 'y)))
                         (scaled (ref part 'width)) (scaled (ref part 'height))))

(define (set-sprite-subpixel-draw! draw part palette x y scale)
  (define (scaled value) (/ (* scale value) 256.0))
  (set-sprite-subpixel-rectangle! draw part palette (+ x (scaled (ref part 'x))) (+ y (scaled (ref part 'y)))
                                  (scaled (ref part 'width)) (scaled (ref part 'height))))

(define (queue-sprite-group! layer depth count prepare!)
  (let* ((buckets (ref layer 'buckets)) (draws (ref layer 'draws))
         (used (ref layer 'used)) (end (+ used count 1)))
    (unless (and (or (<= 0 depth 415) (= depth 448)) (positive? count))
      (error "Invalid OutRunners sprite group"))
    (if (> end (vector-length draws))
        #f
        (let loop ((index (- count 1)) (next (ref buckets depth)))
          (if (negative? index)
              (begin
                (setf! buckets depth next)
                (setf! layer 'used end)
                #t)
              (let ((draw (ref draws (+ used index))))
                (prepare! draw index)
                (setf! draw 'next next)
                (loop (- index 1) draw)))))))

;; A 0x7000 command occupies one entry plus its link. Its bottom is
;; signed 12-bit and inclusive. The four exclusion words are all zero.
(define (queue-sprite-clip! layer depth bottom)
  (queue-sprite-group! layer depth 1
    (lambda (draw index)
      (setf! draw 'part #f)
      (setf! draw 'height (- (modulo (+ bottom 2048) 4096) 2048)))))

(define (queue-sprite! layer depth parts palette x y scale)
  (let ((program (ref (ref layer 'art) 'program)))
    (queue-sprite-group! layer depth (vector-length parts)
      (lambda (draw index)
        (set-sprite-draw! draw (ref parts index) (rom-u16 program (+ palette (* 2 index))) x y scale)))))

;; 0x10e70 sets the jump offsets before the two lists. Center alignment
;; rounds down on even sizes, and the position is signed before offsetting.
(define (sprite-origin position offset size align)
  (- (+ (- (bitwise-and (+ position 2048) 4095) 2048) offset)
     (cond ((= align 1) (- size 1)) ((= align 2) 0)
           (else (quotient (- size 1) 2)))))

(define (sprite-origin-subpixel position offset size align)
  (- (+ position offset)
     (cond ((= align 1) (- size 1.0)) ((= align 2) 0.0)
           (else (* 0.5 (- size 1.0))))))

;; Decode one source scanline into a flat vector of 16-bit sprite pixel
;; words or #f for transparent, honoring the end-of-word marker rule.
;; Returns the number of decoded columns (remaining columns up to
;; stride * per-word are transparent).
(define (decode-sprite-row! out source base mask ram address stride per-word byte?
                            indirect? table color marker transparent)
  (let ((last-col (- per-word 1)))
    (let word-loop ((word 0) (out-idx 0))
      (if (= word stride)
          out-idx
          (let ((offset (+ base (* 4 (bitwise-and (+ address word) mask)))))
            (let col-loop ((column 0) (idx out-idx))
              (if (= column per-word)
                  (word-loop (+ word 1) idx)
                  (let* ((pair (ref source (+ offset (if byte? column (quotient column 2)))))
                         (pen (cond (byte? pair) ((even? column) (quotient pair 16))
                                    (else (bitwise-and pair 15))))
                         (last? (= column last-col))
                         (skip (if (or (zero? column) last?) marker 0)))
                    (if (and (not (= pen skip)) (or indirect? (not (zero? pen))))
                        (let ((value (if indirect?
                                         (let* ((index (if byte? (quotient pen 16) pen))
                                                (entry (rom-u16 ram (+ table (* index 2)))))
                                           (bitwise-ior 32768 (if byte? (+ (bitwise-and entry 65520) (bitwise-and pen 15)) entry)))
                                         (+ color pen))))
                          (setf! out idx (if (and indirect? (= transparent (bitwise-and value transparent))) #f value)))
                        (setf! out idx #f))
                    (if (and last? (not (zero? marker)) (= marker pen))
                        (+ idx 1)
                        (col-loop (+ column 1) (+ idx 1)))))))))))

(define (draw-sprite! layer draw)
  (let* ((art (ref layer 'art)) (program (ref art 'program)) (ram (ref art 'ram))
         (pixels (ref layer 'pixels)) (part (ref draw 'part)) (bottom (ref layer 'bottom))
         (flags (ref part 'flags)) (size (ref part 'size)) (palette (ref draw 'palette))
         (width (ref draw 'width)) (height (ref draw 'height))
         (byte? (positive? (bitwise-and flags 512))) (per-word (if byte? 4 8))
         (stride (bitwise-and (if byte? size (quotient size 2)) 63))
         (lines (quotient size 256)) (bank (ref part 'bank))
         (local? (positive? (bitwise-and flags 1024)))
         (source (if local? ram (ref (ref art 'banks) (quotient bank 2))))
         (base (if local? 0 (* (bitwise-and bank 1) 4194304)))
         (mask (if local? 32767 1048575))
         (indirect? (positive? (bitwise-and flags 8192)))
         (table (* 16 (bitwise-and palette 8191)))
         (color (bitwise-ior 32768 (bitwise-and palette (if byte? 32512 32752))))
         (shadow? (positive? (bitwise-and flags 2048)))
         (marker (if (zero? (bitwise-and flags 256)) (if byte? 255 15) 0))
         (flip-x? (positive? (bitwise-and flags 64)))
         (flip-y? (positive? (bitwise-and flags 128)))
         (transparent (if byte? 2032 2047))
         (viewport (ref layer 'viewport))
         (pitch (ref viewport 'width)) (inset (ref viewport 'inset))
         (clip-inset (if (ref draw 'center-only?) 0 inset))
         (clip-left (- clip-inset)) (clip-right (+ native-raster-width clip-inset))
         (left (sprite-origin (ref draw 'x) (if (zero? (bitwise-and flags 16)) 0 (rom-u16 program 69236))
                              width (bitwise-and flags 3)))
         (top (sprite-origin (ref draw 'y) (if (zero? (bitwise-and flags 32)) 0 (rom-u16 program 69234))
                             height (bitwise-and (quotient flags 4) 3))))
    ;; The last pen of each source word can end a line even when scaling
    ;; drops it. Interior pens of the same value are ordinary colors.
    (define (draw-line! y address step)
      (let ((row-base (+ (* y pitch) inset)) (exclude-origin? (and bottom (zero? y)))
            (last-col (- per-word 1)) (x0 (if flip-x? (+ left width -1) left))
            (x-dir (if flip-x? -1 1)))
        (let loop ((word 0) (column 0) (dx 0) (fraction 0))
          (when (< dx width)
            (if (and (>= fraction 65536) (< column last-col))
                (let ((skip-cols (min (- last-col column) (quotient fraction 65536))))
                  (loop word (+ column skip-cols) dx (- fraction (* skip-cols 65536))))
                (let* ((offset (+ base (* 4 (bitwise-and (+ address word) mask))))
                       (pair (ref source (+ offset (if byte? column (quotient column 2)))))
                       (pen (cond (byte? pair) ((even? column) (quotient pair 16))
                                  (else (bitwise-and pair 15))))
                       (last? (= column last-col))
                       (skip (if (or (zero? column) last?) marker 0)))
                  (let repeat ((dest-x dx) (acc fraction))
                    (cond ((= dest-x width) #t)
                          ((< acc 65536)
                           (when (and (not (= pen skip)) (or indirect? (not (zero? pen))))
                             (let ((x (+ x0 (* x-dir dest-x))))
                               (when (and (<= clip-left x) (< x clip-right) (not (and exclude-origin? (zero? x))))
                                 (let ((value (if indirect?
                                                  (let* ((index (if byte? (quotient pen 16) pen))
                                                         (entry (rom-u16 ram (+ table (* index 2)))))
                                                    (bitwise-ior 32768 (if byte? (+ (bitwise-and entry 65520) (bitwise-and pen 15)) entry)))
                                                  (+ color pen))))
                                   (when (or (not indirect?) (not (= transparent (bitwise-and value transparent))))
                                     (let ((dest (+ row-base x)))
                                       (setf! pixels dest (if shadow? (bitwise-and (ref pixels dest) 32767) value))))))))
                           (repeat (+ dest-x 1) (+ acc step)))
                          ((not last?) (loop word (+ column 1) dest-x (- acc 65536)))
                          ((or (zero? marker) (not (= marker pen)))
                           (loop (+ word 1) 0 dest-x (- acc 65536)))))))))))

    (when (and (positive? width) (positive? height) (positive? stride) (positive? lines)
               (< left clip-right) (> (+ left width) clip-left))
      (let ((step (quotient (* 65536 stride per-word) width))
            (vertical (quotient (* 65536 lines) height)))
        (let loop ((dy 0))
          (when (< dy height)
            (let ((y (+ top (if flip-y? (- height 1 dy) dy))))
              (when (and (<= 0 y) (< y raster-height) (or (not bottom) (<= y bottom)))
                (draw-line! y (+ (ref part 'address) (* stride (quotient (* dy vertical) 65536))) step)))
            (loop (+ dy 1))))))))

;; 0xf626..0xf722 chains 52 runs of eight buckets, low index first.
(define (draw-sprite-layer! layer)
  (let ((buckets (ref layer 'buckets)))
    (setf! layer 'bottom #f)
    (let scan ((depth 0))
      (when (< depth 416)
        (let group ((draw (ref buckets depth)))
          (when draw
            (if (ref draw 'part)
                (draw-sprite! layer draw)
                (setf! layer 'bottom (ref draw 'height)))
            (group (ref draw 'next))))
        (scan (+ depth 1))))
    (ref layer 'pixels)))

;; Initial mixer mode 0xd uses bits 12..13 for priority, independently
;; of the depth buckets. The two shadow codes are not palette indices.
(define (sprite-priority program pixel)
  (let ((group (bitwise-and (quotient pixel 4096) 3)))
    (bitwise-and (rom-u16 program (+ 68898 (* 2 group))) 15)))

(define (sprite-color-index pixel)
  (and (not (= (bitwise-and pixel 32767) 32767))
       (not (= (bitwise-and pixel 4094) 4094))
       (bitwise-and pixel 4095)))
