(include "road-layer.ss")
(include "palette.ss")
(include "sprites.ss")

(define RaceArt (struct 'RaceArt '(roms road sprites)))
(define RaceVideo (struct 'RaceVideo '(palette panorama panorama-bank road-pages offset)))
(define RaceView
  (struct 'RaceView '(art palette panorama panorama-bank background road sprites pixels width
                      turn animation fades fade-index lane-palette destination-fades palette-cycles timed-fades panorama-sprites published)))
(include "panorama.ss")
(define BackgroundScroll (struct 'BackgroundScroll '(x y)))

;; Copy the common rectangle without touching columns outside it.
(define (copy-rgba-center! dest dest-width source source-width)
  (let* ((width (min dest-width source-width)) (bytes (* 4 width))
         (dest-offset (* 2 (- dest-width width))) (source-offset (* 2 (- source-width width))))
    (let rows ((y 0))
      (when (< y 224)
        (let ((start (+ source-offset (* 4 y source-width))))
          (bytevector-copy! dest (+ dest-offset (* 4 y dest-width)) source start (+ start bytes)))
        (rows (+ y 1))))))

(define (read-race-art roms)
  (RaceArt roms (read-road-art roms) (make-sprite-art roms)))

(define (make-layer-view art section palette panorama bank)
  (make-layer-view-in art section palette panorama bank 320))

(define (make-layer-view-in art section palette panorama bank width)
  (let ((count (* width 224)))
    (RaceView art palette panorama bank (make-vector count #f)
              (make-road-layer-in (ref art 'road) section width) (make-sprite-layer-in (ref art 'sprites) width)
              (make-bytevector (* count 4) 0) width #f #f '() 0 #f '() '() '() '() #f)))

;; Section is the header number, not the directory slot (31 aliases 30).
;; 0x17858: tile bank for the section's panorama is at 0x17e15[section].
(define (make-race-view art section)
  (make-race-view-in art section 320))

(define (make-race-view-in art section width)
  (unless (and (integer? section) (<= 0 section) (<= section 30))
    (error "Invalid OutRunners view section"))
  (let* ((roms (ref art 'roms)) (program (ref roms 'program))
         (panorama (and (positive? section) (ref program (+ 97740 section))))
         (bank (ref program (+ 97813 section)))
         (road (- (rom-u32 program (+ 203832 (* 4 section))) 1048576))
         (view (make-layer-view-in art section (make-race-palette roms section panorama)
                                   (read-panorama (ref roms 'data) panorama) bank width)))
    (setf! view 'lane-palette (- (rom-u32 (ref roms 'data) road) 1048576))
    (schedule-panorama-effects! view section #t)
    (when panorama
      (start-destination-fade! view panorama)
      (start-panorama-animation! view panorama))
    view))

;; The selectors latch, not the underlying tile memory. Scratch page
;; copies remain visible through a selector that already points at them.
(define (race-video view pages offset)
  (RaceVideo (ref view 'palette) (vector-copy (ref view 'panorama) 0 4)
             (ref view 'panorama-bank) pages offset))

(define (still-video view rows lanes)
  (race-video view (road-pages (ref view 'road) rows lanes) 0))

;; The walk builds the next palette while the previous one is still
;; visible. Copy only on the first write after publication.
(define (writable-palette! view)
  (let ((published (ref view 'published)) (palette (ref view 'palette)))
    (when (and published (eq? palette (ref published 'palette)))
      (setf! view 'palette (vector-copy palette 0 16384)))
    (ref view 'palette)))

;; 0x17abb uses full yaw during the turn, quarter yaw otherwise.
(define (background-scroll data yaw pitch origin limit turning?)
  (let ((vertical (+ (floor (/ (road-sine data pitch) 64)) origin -1)))
    (BackgroundScroll (- (if turning? yaw (quotient (bitwise-and yaw 65535) 4)) 160)
                      (if (negative? vertical) 0 (min vertical (- 384 limit))))))

(define (draw-background! view video scroll)
  (let* ((roms (ref (ref view 'art) 'roms)) (tiles (ref roms 'tiles))
         (control (rom-u16 (ref roms 'program) 68932))
         (pages (ref video 'panorama)) (bank (ref video 'panorama-bank))
         (pixels (ref view 'background)) (width (ref view 'width))
         (start (- (ref scroll 'x) (quotient (- width 320) 2))))
    (let loop ((y 0))
      (when (< y 224)
        (draw-tile-span! tiles bank pages pixels width y start (+ y (ref scroll 'y)) control)
        (loop (+ y 1))))
    pixels))

;; Shadows halve five-bit channels before conversion, not the final bytes.
(define (write-race-color! pixels offset color shadow?)
  (let ((rgb (if shadow? (quotient (bitwise-and color 31710) 2) color)))
    (setf! pixels offset (* 8 (bitwise-and rgb 31)))
    (setf! pixels (+ offset 1) (* 8 (bitwise-and (arithmetic-shift rgb -5) 31)))
    (setf! pixels (+ offset 2) (* 8 (bitwise-and (arithmetic-shift rgb -10) 31)))
    (setf! pixels (+ offset 3) 255)))

;; Initial priorities put the road above the panorama.
(define (compose-race! view palette)
  (let ((program (ref (ref (ref view 'art) 'roms) 'program)))
    (compose-layers! view palette (ref (ref view 'road) 'pixels) (ref view 'background)
                     (bitwise-and (rom-u16 program 68936) 15) (bitwise-and (rom-u16 program 68932) 15))))

;; A sprite wins a tie, but a shadow below an opaque tile cannot darken that tile.
(define (compose-layers! view palette road background road-priority sky-priority)
  (let* ((program (ref (ref (ref view 'art) 'roms) 'program))
         (pixels (ref view 'pixels))
         (sprites (ref (ref view 'sprites) 'pixels))
         (backdrop (+ (* 64 (bitwise-and (rom-u16 program 68942) 240))
                      (bitwise-and (rom-u16 program 69082) 7680)))
         (prio0 (bitwise-and (rom-u16 program 68898) 15))
         (prio1 (bitwise-and (rom-u16 program 68900) 15))
         (prio2 (bitwise-and (rom-u16 program 68902) 15))
         (prio3 (bitwise-and (rom-u16 program 68904) 15)))
    (let loop ((index 0) (offset 0))
      (when (< index (vector-length road))
        (let* ((surface (ref road index))
               (sprite (ref sprites index)))
          (if (= sprite 65535)
              (let ((color (ref palette (or surface (ref background index) backdrop))))
                (unless color (error "Uninitialized OutRunners palette entry"))
                (setf! pixels offset (* 8 (bitwise-and color 31)))
                (setf! pixels (+ offset 1) (* 8 (bitwise-and (arithmetic-shift color -5) 31)))
                (setf! pixels (+ offset 2) (* 8 (bitwise-and (arithmetic-shift color -10) 31)))
                (setf! pixels (+ offset 3) 255))
              (let* ((sky (and (not surface) (ref background index)))
                     (priority (cond (surface road-priority) (sky sky-priority) (else 1)))
                     (group (bitwise-and (arithmetic-shift sprite -12) 3))
                     (sprio (cond ((zero? group) prio0) ((= group 1) prio1)
                                  ((= group 2) prio2) (else prio3)))
                     (front? (>= sprio priority))
                     (ink (and front?
                               (not (= (bitwise-and sprite 32767) 32767))
                               (not (= (bitwise-and sprite 4094) 4094))
                               (bitwise-and sprite 4095)))
                     (shadow? (and front? (or (not ink) (< sprite 32768))))
                     (color (ref palette (or ink surface sky backdrop))))
                (unless color (error "Uninitialized OutRunners palette entry"))
                (let ((rgb (if shadow? (quotient (bitwise-and color 31710) 2) color)))
                  (setf! pixels offset (* 8 (bitwise-and rgb 31)))
                  (setf! pixels (+ offset 1) (* 8 (bitwise-and (arithmetic-shift rgb -5) 31)))
                  (setf! pixels (+ offset 2) (* 8 (bitwise-and (arithmetic-shift rgb -10) 31)))
                  (setf! pixels (+ offset 3) 255)))))
        (loop (+ index 1) (+ offset 4))))
    pixels))

;; The caller clears and queues this output's sprites before drawing.
;; Pixels are borrowed until the next composition on this view.
(define (draw-race-view! view rows video scroll)
  (draw-background! view video scroll)
  (draw-road-layer! (ref view 'road) rows (ref video 'road-pages))
  (draw-sprite-layer! (ref view 'sprites))
  (compose-race! view (race-mixer-palette (ref video 'palette) (ref video 'offset))))
