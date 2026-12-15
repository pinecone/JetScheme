(include "tiles.ss")

(define RoadArt (struct 'RoadArt '(program tiles pages)))
(define SideTransition (struct 'SideTransition '(side table requested? alternate? step source target)))
(define RoadLayer (struct 'RoadLayer '(art lanes left-trans right-trans layout memory pages pixels viewport frac)))

(define (read-road-art roms)
  (RoadArt (ref roms 'program) (ref roms 'tiles) (read-tile-pages (ref roms 'data) 38264)))

;; 0x176b0 and 0x17720 name four scratch pages per side, private to the
;; output. The remaining pages are immutable and shared between views.
(define (make-side-transition program memory side)
  (let ((table (if (zero? side) 95920 96032)))
    (let loop ((index 0))
      (when (< index 4)
        (setf! memory (ref program (+ table 24 index)) (make-bytevector 1024 0))
        (loop (+ index 1))))
    (SideTransition side table #f #f #f 0 0)))

(define (make-road-layer art section)
  (make-road-layer-in art section native-viewport))

(define (make-road-layer-in art section viewport)
  (unless (and (integer? section) (<= 0 section) (< section 32))
    (error "Invalid OutRunners road section"))
  (let* ((program (ref art 'program)) (memory (vector-copy (ref art 'pages) 0 128))
         (left (make-side-transition program memory 0)) (right (make-side-transition program memory 1)))
    (RoadLayer art (ref program (+ 248960 section)) left right
               (bytevector-copy program 95160 95220) memory #f
               (make-vector (* (ref viewport 'width) raster-height) #f) viewport
               (make-vector raster-height 0.0))))

;; 0x174d7 repeats the same ten scratch selectors for all lane counts.
;; The settled tables contain thirty selectors. Never change the other side.
(define (set-side-layout! layer trans offset count)
  (let ((program (ref (ref layer 'art) 'program)) (layout (ref layer 'layout))
        (base (+ (ref trans 'table) offset)) (side (ref trans 'side)))
    (let loop ((index 0))
      (when (< index 30)
        (setf! layout (+ (* 2 index) side) (ref program (+ base (modulo index count))))
        (loop (+ index 1))))))

(define (begin-side-transition! layer trans)
  (let* ((normal (+ (ref trans 'table) (* 4 (- (ref layer 'lanes) 3))))
         (alternate (+ normal 12)) (reverse? (ref trans 'alternate?)))
    (setf! trans 'source (if reverse? alternate normal))
    (setf! trans 'target (if reverse? normal alternate))
    (setf! trans 'step 0)))

;; 0x174b5/0x175dc stage one complete page per walk. Then 0x17535/0x1765c
;; copy 16 halfwords per page per walk. Only the first 512 bytes are copied
;; before the selectors switch to the complete target pages.
(define (step-side-transition! layer trans)
  (when (and (not (ref trans 'step)) (not (eq? (ref trans 'alternate?) (ref trans 'requested?))))
    (begin-side-transition! layer trans))
  (let ((step (ref trans 'step)))
    (when step
      (let ((program (ref (ref layer 'art) 'program)) (memory (ref layer 'memory)))
        (define (copy! source index start end)
          (let ((scratch (ref program (+ (ref trans 'table) 24 index)))
                (page (ref program (+ source index))))
            (bytevector-copy! (ref memory scratch) start (ref memory page) start end)))
        (cond ((< step 4)
               (copy! (ref trans 'source) step 0 1024)
               (when (= step 3) (set-side-layout! layer trans 32 10)))
              (else
               (let ((start (* 32 (- step 4))))
                 (let loop ((index 0))
                   (when (< index 4)
                     (copy! (ref trans 'target) index start (+ start 32))
                     (loop (+ index 1)))))))
        (if (= step 19)
            (let ((alternate? (not (ref trans 'alternate?))))
              (setf! trans 'alternate? alternate?)
              (set-side-layout! layer trans (if alternate? 52 82) 30)
              (setf! trans 'step #f))
            (setf! trans 'step (+ step 1)))))))

(define (step-road-layer! layer)
  (step-side-transition! layer (ref layer 'left-trans))
  (step-side-transition! layer (ref layer 'right-trans)))

(define (apply-road-tag! layer tag)
  (define (toggle! trans) (setf! trans 'requested? (not (ref trans 'requested?))))
  (when (or (= tag 1) (= tag 3)) (toggle! (ref layer 'left-trans)))
  (when (or (= tag 2) (= tag 3)) (toggle! (ref layer 'right-trans))))

;; 0x16dde indexes five page combinations per lane count. The addition
;; wraps at sixteen bits before the logical shift, including for left turns.
(define (road-page-offset lanes scroll)
  (let ((column (quotient (bitwise-and (+ scroll 1279) 65535) 512)))
    (unless (and (<= 3 lanes) (<= lanes 5) (< column 5))
      (error "OutRunners road outside the page table"))
    (+ (* 20 (- lanes 3)) (* 4 column))))

;; 0x170f1 saves the full profile's bottom scroll before the midpoint
;; scan. 0x16df6 copies the selectors before the side callbacks run.
(define (road-pages layer rows lanes)
  (let* ((layout (ref layer 'layout)) (memory (ref layer 'memory))
         (active (if (zero? lanes) (ref layer 'lanes) lanes))
         (base (road-page-offset active (floor (+ 0.5 (ref (ref rows 'scroll) 223))))))
    (define (page index) (ref memory (ref layout (+ base index))))
    (vector (page 0) (page 1) (page 2) (page 3))))

(define (draw-road-layer! layer rows pages)
  (let* ((art (ref layer 'art)) (program (ref art 'program))
         (tiles (ref art 'tiles)) (pixels (ref layer 'pixels))
         (scroll (ref rows 'scroll)) (select (ref rows 'select))
         (frac (ref layer 'frac))
         (viewport (ref layer 'viewport)) (width (ref viewport 'width))
         (origin (- (rom-u16 program 93874) (ref viewport 'inset)))
         (control (rom-u16 program 68936)))
    (let lines ((y 0))
      (when (< y raster-height)
        (setf! frac y 0.0)
        (draw-tile-span! tiles 0 pages pixels width y (+ origin (floor (+ 0.5 (ref scroll y)))) (ref select y) control)
        (lines (+ y 1))))
    pixels))

(define (draw-road-layer-subpixel! layer rows pages)
  (let* ((art (ref layer 'art)) (program (ref art 'program))
         (tiles (ref art 'tiles)) (pixels (ref layer 'pixels))
         (scroll (ref rows 'scroll)) (select (ref rows 'select))
         (frac (ref layer 'frac))
         (viewport (ref layer 'viewport)) (width (ref viewport 'width))
         (origin (- (rom-u16 program 93874) (ref viewport 'inset)))
         (control (rom-u16 program 68936)))
    (let lines ((y 0))
      (when (< y raster-height)
        (let* ((fs (ref scroll y))
               (is (floor fs)))
          (setf! frac y (- fs is))
          (draw-tile-span! tiles 0 pages pixels width y (+ origin is) (ref select y) control))
        (lines (+ y 1))))
    pixels))
