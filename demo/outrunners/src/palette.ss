;; 0x11948..0x119a5: the mixer adds a signed six-bit offset, not a
;; multiplier. The first VBLANK B both loads the record and adds its step.
(define MixerFade (struct 'MixerFade '(value step target)))

(define (read-mixer-fade program address)
  (MixerFade (ref program address) (ref program (+ address 1)) (ref program (+ address 2))))

(define (advance-mixer-fade! fade)
  (when (positive? (ref fade 'step))
    (let ((value (modulo (+ (ref fade 'value) (ref fade 'step)) 64)))
      (setf! fade 'value value)
      (when (= value (ref fade 'target)) (setf! fade 'step 0)))))

;; 0x10d22 selects the same RGB offsets for the road, panorama, sprites
;; and backdrop. Clamp before shadowing, including white record transitions.
(define (race-mixer-palette palette offset)
  (define (channel word shift)
    (min 31 (max 0 (+ offset (bitwise-and (arithmetic-shift word shift) 31)))))
  (if (zero? offset) palette
      (let ((adjusted (make-vector 16384 #f)))
        (let loop ((index 0))
          (when (< index 16384)
            (let ((word (ref palette index)))
              (when word
                (setf! adjusted index (+ (channel word 0) (* 32 (channel word -5))
                                         (* 1024 (channel word -10))))))
            (loop (+ index 1))))
        adjusted)))

;; The upper address alias supplies the low bit of each channel in
;; bits 12..14. Palette RAM itself is always xBBBBBGGGGGRRRRR.
(define (unpack-palette-color word)
  (+ (bitwise-and word 32768)
     (* 2 (bitwise-and word 15)) (bitwise-and (quotient word 4096) 1)
     (* 4 (bitwise-and word 240)) (* 32 (bitwise-and (quotient word 8192) 1))
     (* 8 (bitwise-and word 3840)) (* 1024 (bitwise-and (quotient word 16384) 1))))

;; 0x11881 and 0x118af both write byte addresses. With the initial
;; mixer control at 0x10d70, every write also updates the other half.
(define (upload-colors! palette source start address count)
  (let ((base (quotient (bitwise-and address 32767) 2)) (packed? (>= address 32768)))
    (let loop ((index 0))
      (when (< index count)
        (let* ((word (rom-u16 source (+ start (* 2 index))))
               (color (if packed? (unpack-palette-color word) word))
               (dest (+ base index)))
          (setf! palette dest color)
          (setf! palette (bitwise-xor dest 8192) color))
        (loop (+ index 1))))))

(define (upload-direct-palette! palette source offset)
  (upload-colors! palette source (+ offset 4) (rom-u16 source offset)
                  (quotient (rom-u16 source (+ offset 2)) 2)))

;; A repeat advances the destination but reuses the same sixteen colors.
(define (upload-palette-blocks! palette data offset)
  (upload-palette-directory! palette data data offset))

(define (upload-palette-directory! palette data directory offset)
  (let ((count (quotient (rom-u32 directory offset) 8)))
    (let loop ((index 0))
      (when (< index count)
        (let* ((entry (+ offset 4 (* 8 index)))
               (source (- (rom-u32 directory entry) 1048576))
               (address (rom-u16 directory (+ entry 4)))
               (copies (rom-u16 directory (+ entry 6))))
          (let copy ((number 0))
            (when (< number copies)
              (upload-colors! palette data source (+ address (* number 32)) 16)
              (copy (+ number 1)))))
        (loop (+ index 1))))))

;; 0x1181d: upload direct section palette into existing persistent palette RAM.
(define (upload-direct-section-palette! palette roms number)
  (let* ((program (ref roms 'program)) (data (ref roms 'data))
         (address (rom-u32 program (+ 204252 (* 4 number)))))
    (if (< address 1048576)
        (upload-direct-palette! palette program address)
        (upload-direct-palette! palette data (- address 1048576)))))

;; 0x1181d + 0x16f53 + 0x178aa: upload section, road, and panorama palettes
;; onto persistent palette RAM without clearing the prior section's bank.
(define (upload-section-palette! palette roms section panorama)
  (let* ((program (ref roms 'program)) (data (ref roms 'data))
         (road (- (rom-u32 program (+ 203832 (* 4 section))) 1048576)))
    (upload-direct-section-palette! palette roms section)
    (upload-palette-blocks! palette data (+ road 4))
    (when panorama
      (upload-palette-blocks! palette data (- (rom-u32 program (+ 202956 (* 4 panorama))) 1048576)))
    palette))

;; 0x1873c / 0x18758 / 0x187ed..0x1890a: per-channel +-1 RGB palette fade.
(define PaletteFade (struct 'PaletteFade '(colors deltas address copies speed timer)))

;; 0x1880d staggers all fade objects on this output with one byte counter.
;; 0x1883e initializes one color per walk; walk 16 also decrements the timer.
(define (queue-palette-fades! view trans forward?)
  (let* ((data (ref (ref (ref view 'art) 'roms) 'data))
         (serial (ref view 'fade-index)) (count (quotient (rom-u32 data trans) 12))
         (fades '()))
    (let loop ((i 0))
      (when (< i count)
        (let* ((entry (+ trans 4 (* 12 i)))
               (src (- (rom-u32 data (+ entry (if forward? 0 4))) 1048576))
               (dst (- (rom-u32 data (+ entry (if forward? 4 0))) 1048576))
               (address (rom-u16 data (+ entry 8)))
               (copies (ref data (+ entry 10)))
               (speed (max 1 (ref data (+ entry 11))))
               (colors (make-vector 16 0))
               (deltas (make-vector 48 0)))
          (let init ((c 0))
            (when (< c 16)
              (let* ((w0 (rom-u16 data (+ src (* 2 c))))
                     (w1 (rom-u16 data (+ dst (* 2 c))))
                     (c0 (if (>= address 32768) (unpack-palette-color w0) w0))
                     (c1 (if (>= address 32768) (unpack-palette-color w1) w1)))
                (setf! colors c c0)
                (setf! deltas (* 3 c) (- (bitwise-and c0 31) (bitwise-and c1 31)))
                (setf! deltas (+ (* 3 c) 1) (- (bitwise-and (arithmetic-shift c0 -5) 31)
                                               (bitwise-and (arithmetic-shift c1 -5) 31)))
                (setf! deltas (+ (* 3 c) 2) (- (bitwise-and (arithmetic-shift c0 -10) 31)
                                               (bitwise-and (arithmetic-shift c1 -10) 31))))
              (init (+ c 1))))
          (set! fades (cons (PaletteFade colors deltas address copies speed (+ 16 (modulo serial speed))) fades))
          (set! serial (modulo (+ serial 1) 256)))
        (loop (+ i 1))))
    (setf! view 'fade-index serial)
    (let ((batch (reverse fades)))
      (setf! view 'fades (append (ref view 'fades) batch))
      batch)))

;; 0x18926 adds the combined channel steps to the packed color. Each
;; delta stops at its target, so no step can carry into another channel.
(define (advance-fade-colors! fade)
  (let ((colors (ref fade 'colors)) (deltas (ref fade 'deltas)) (changed? #f))
    (define (step index weight)
      (let ((delta (ref deltas index)))
        (if (zero? delta) 0
            (let ((direction (if (negative? delta) 1 -1)))
              (set! changed? #t)
              (setf! deltas index (+ delta direction))
              (* weight direction)))))
    (let loop ((color 0) (index 0))
      (when (< color 16)
        (setf! colors color (+ (ref colors color) (step index 1)
                               (step (+ index 1) 32) (step (+ index 2) 1024)))
        (loop (+ color 1) (+ index 3))))
    changed?))

;; 0x18906 retires without submitting another palette write. A zero
;; timer also lets the owning callback cancel a batch before this walk.
(define (step-palette-fades! view fades)
  (define (step! fade)
    (let ((ticks (ref fade 'timer)))
      (cond ((zero? ticks) #f)
            ((> ticks 1) (setf! fade 'timer (- ticks 1)) #t)
            ((not (advance-fade-colors! fade)) (setf! fade 'timer 0) #f)
            (else
             (setf! fade 'timer (ref fade 'speed))
             (let ((palette (writable-palette! view))
                   (colors (ref fade 'colors)) (count (* 16 (ref fade 'copies)))
                   (base (quotient (bitwise-and (ref fade 'address) 32767) 2)))
               (let copy ((index 0))
                 (when (< index count)
                   (let ((dest (+ base index)) (color (ref colors (modulo index 16))))
                     (setf! palette dest color)
                     (setf! palette (bitwise-xor dest 8192) color))
                   (copy (+ index 1)))))
             #t))))
  (filter step! fades))

;; 0x11800, 0x3209, 0x1181d. Section records can live in either ROM.
(define (make-base-palette roms)
  (let* ((program (ref roms 'program)) (data (ref roms 'data))
         (palette (make-vector 16384 #f)))
    (upload-direct-palette! palette program 202044)
    (upload-direct-palette! palette program 202560)
    (upload-direct-palette! palette data 342276)
    palette))

(define (make-race-palette roms section panorama)
  (let ((data (ref roms 'data)) (palette (make-base-palette roms)))
    (upload-direct-section-palette! palette roms 40)
    (upload-palette-blocks! palette data 260564)
    (upload-section-palette! palette roms section panorama)))
