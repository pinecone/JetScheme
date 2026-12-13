;; 0x177f5 loads the settled quadrants. In motion the same directory
;; also supplies four approach pages and one shared seam page (0x17918).
(define (panorama-directory data index)
  (- (rom-u32 data (+ 38548 (* 4 index))) 1048576))

(define (read-panorama-pages data directory count)
  (let ((pages (make-vector count #f)))
    (let loop ((index 0))
      (when (< index count)
        (setf! pages index (read-tile-page data (- (rom-u32 data (+ directory (* 4 index))) 1048576)))
        (loop (+ index 1))))
    pages))

(define (read-panorama data index)
  (read-panorama-pages data (if index (+ (panorama-directory data index) 16) 38532) 4))

(define (panorama-data-offset program table index)
  (- (rom-u32 program (+ table (* 4 index))) 1048576))

(define (queue-panorama-fade! view table index)
  (let ((program (ref (ref (ref view 'art) 'roms) 'program)))
    (queue-palette-fades! view (panorama-data-offset program table index) #t)))

;; 0x18777 tracks only this batch, not concurrent road or approach fades.
;; #f means the approach has started but the destination hasn't been queued.
(define (start-destination-fade! view index)
  (setf! view 'destination-fades (queue-panorama-fade! view 203540 index)))

(define PaletteCycle (struct 'PaletteCycle '(delay lifetime cursor period ticks running?)))

(define TimedFade (struct 'TimedFade '(delay table batch)))
(define PanoramaSprite
  (struct 'PanoramaSprite '(kind number palette anchor offset radius start-distance
                           entered? leaving? delay remaining frame odd? scale y previous)))

;; 0x17e34: the second half of the directory is for in-section turns.
(define (schedule-panorama-effects! view slot direct?)
  (let* ((program (ref (ref (ref view 'art) 'roms) 'program))
         (directory (rom-u32 program (+ 99364 (* 4 slot))))
         (end (+ directory 4 (rom-u32 program directory))))
    (define (add! field effect)
      (setf! view field (append (ref view field) (list effect))))
    (let loop ((entry (+ directory 4)))
      (when (< entry end)
        (let* ((callback (rom-u32 program entry)) (record (rom-u32 program (+ entry 4)))
               (first (rom-u32 program record)) (second (rom-u32 program (+ record 4))))
          (cond ((= callback 97895)
                 (let ((period (rom-u16 program (+ record 8))))
                   (add! 'palette-cycles
                         (PaletteCycle (rom-u16 program record) (rom-u16 program (+ record 2))
                                       (- second 1048576) period period #f))))
                ((= callback 98070)
                 (add! 'timed-fades (TimedFade first (- second 1048576) #f)))
                (else
                 (let ((kind (cond ((= callback 98439) 'fixed) ((= callback 98654) 'growing)
                                   ((= callback 99127) 'flashing)
                                   (else (error "Unknown panorama callback")))))
                   (add! 'panorama-sprites
                         (PanoramaSprite kind first (rom-u16 program (+ record 4))
                                         (rom-u16 program (+ record 6)) (rom-u16 program (+ record 8))
                                         (rom-u16 program (+ record 10))
                                         (and (eq? kind 'growing) (rom-u32 program (+ record 12)))
                                         direct? #f #f 0 0 #f 256 0 #f))))))
        (loop (+ entry 8))))))

;; 0x17efa: a negative displacement is relative to the following word.
(define (advance-panorama-palette! view cycle)
  (let* ((data (ref (ref (ref view 'art) 'roms) 'data))
         (cursor (ref cycle 'cursor)) (word (rom-u32 data cursor))
         (entry (if (< word 2147483648) cursor (+ cursor 4 word -4294967296))))
    (upload-palette-blocks! (writable-palette! view) data (- (rom-u32 data entry) 1048576))
    (setf! cycle 'cursor (+ entry 4))))

;; 0x17e84..0x17f15: lifetime counts even while waiting for the fade.
;; Only a cycle that has started retires when the approach flag is set.
(define (step-palette-cycle! view cycle ready?)
  (when (positive? (ref cycle 'delay))
    (setf! cycle 'delay (- (ref cycle 'delay) 1)))
  (cond ((positive? (ref cycle 'delay)) #t)
        ((= (ref cycle 'lifetime) 1) #f)
        (else
         (when (positive? (ref cycle 'lifetime))
           (setf! cycle 'lifetime (- (ref cycle 'lifetime) 1)))
         (when ready?
           (setf! cycle 'running? #t)
           (setf! cycle 'ticks (- (ref cycle 'ticks) 1))
           (when (zero? (ref cycle 'ticks))
             (setf! cycle 'ticks (ref cycle 'period))
             (advance-panorama-palette! view cycle)))
         (or ready? (not (ref cycle 'running?))))))

;; 0x17f16 waits for the destination, then owns only its own fade batch.
;; 0x17fba cancels the surviving members on the next approach.
(define (step-timed-fade! view effect ready?)
  (let ((batch (ref effect 'batch)))
    (when (positive? (ref effect 'delay))
      (setf! effect 'delay (- (ref effect 'delay) 1)))
    (cond (batch
           (if ready?
               (let loop ((rest batch))
                 (and (not (null? rest))
                      (or (positive? (ref (car rest) 'timer)) (loop (cdr rest)))))
               (begin (for-each (lambda (fade) (setf! fade 'timer 0)) batch) #f)))
          ((or (not ready?) (positive? (ref effect 'delay))) #t)
          (else
           (setf! effect 'batch (queue-palette-fades! view (ref effect 'table) #t))
           (not (null? (ref effect 'batch)))))))

(define (step-panorama-cycles! view)
  (let ((ready? (null? (ref view 'destination-fades))))
    (unless (null? (ref view 'timed-fades))
      (setf! view 'timed-fades
             (filter (lambda (effect) (step-timed-fade! view effect ready?)) (ref view 'timed-fades))))
    (unless (null? (ref view 'palette-cycles))
      (setf! view 'palette-cycles
             (filter (lambda (cycle) (step-palette-cycle! view cycle ready?)) (ref view 'palette-cycles)))))
  ;; 0x11f2c walks in append order. The 0x187b6 observer runs after the
  ;; section callbacks but before its own fades, so they see zero next walk.
  (let ((batch (ref view 'destination-fades)))
    (when (and batch (not (null? batch)))
      (setf! view 'destination-fades (filter (lambda (fade) (positive? (ref fade 'timer))) batch)))))

;; 0x17b08 and 0x17b88 replace the two bottom or top quadrant selectors
;; together. Each frame refers to one shared page, not two adjacent pages.
(define PanoramaAnimation (struct 'PanoramaAnimation '(frames pair period ticks frame)))

(define (start-panorama-animation! view index)
  (let ((variant (cond ((= index 5) -1) ((or (= index 7) (= index 8)) 0)
                       ((= index 38) 1) ((= index 37) 2) (else #f))))
    (when variant
      (let* ((roms (ref (ref view 'art) 'roms)) (program (ref roms 'program))
             (bottom? (negative? variant)) (period (if bottom? 2 3))
             (directory (- (rom-u32 program (if bottom? 97136 (+ 97268 (* 8 variant)))) 1048576))
             (pages (read-tile-pages (ref roms 'data) directory))
             (frames (make-vector (if bottom? 4 3) #f)))
        (let loop ((frame 0))
          (when (< frame (vector-length frames))
            (let ((selector (+ (if bottom? 97144 97292) (* 4 frame))))
              (setf! frames frame (ref pages (ref program selector))))
            (loop (+ frame 1))))
        ;; 0x17b35/0x17bb8 see the queue busy on creation. Only 0x8f0,
        ;; outside the object walk, can drain it. Assume one wait interval.
        (setf! view 'animation (PanoramaAnimation frames (if bottom? 2 0) period (+ period 1) 0))))))

(define (step-panorama-animation! view animation)
  (let ((ticks (- (ref animation 'ticks) 1)))
    (if (positive? ticks) (setf! animation 'ticks ticks)
        (let* ((frames (ref animation 'frames)) (pair (ref animation 'pair))
               (frame (modulo (+ (ref animation 'frame) 1) (vector-length frames)))
               (pages (ref view 'panorama)))
          (setf! animation 'ticks (ref animation 'period))
          (setf! animation 'frame frame)
          (setf! pages pair (ref frames frame))
          (setf! pages (+ pair 1) (ref frames frame))))))

(define PanoramaTurn (struct 'PanoramaTurn '(index side pages phase)))

(define (begin-panorama-turn! view index side)
  (let* ((data (ref (ref (ref view 'art) 'roms) 'data))
         (pages (read-panorama-pages data (panorama-directory data index) 9)))
    (setf! view 'animation #f)
    (setf! view 'turn (PanoramaTurn index side pages 'queued))))

;; The two alternating page ranges have identical relative selectors.
;; 0x17aa7 writes four page numbers per change, not four successive frames.
(define (select-panorama-pages! view turn program step)
  (let ((offset (+ 97612 (* 16 (ref turn 'side)) (* 4 step)))
        (pages (ref turn 'pages)) (visible (ref view 'panorama)))
    (let loop ((slot 0))
      (when (< slot 4)
        (setf! visible slot (ref pages (- (ref program (+ offset slot)) 1)))
        (loop (+ slot 1))))))

;; 0x17986..0x17ab6 uses the absolute signed 12-bit camera yaw. The
;; outbound and returning thresholds belong to different callback states.
(define (step-panorama-turn! view turn yaw)
  (let* ((roms (ref (ref view 'art) 'roms)) (program (ref roms 'program))
         (data (ref roms 'data)) (index (ref turn 'index))
         (angle (abs (- (modulo (+ yaw 2048) 4096) 2048)))
         (phase (ref turn 'phase)))
    (cond ((eq? phase 'queued) (setf! turn 'phase 'outbound))
          ((eq? phase 'outbound)
           (when (positive? angle)
             (setf! view 'destination-fades #f)
             (upload-palette-blocks! (writable-palette! view) data (panorama-data-offset program 202956 index))
             (setf! view 'panorama-bank (ref program (+ 97771 index)))
             (select-panorama-pages! view turn program 0)
             (setf! turn 'phase 'seam)))
          ((eq? phase 'seam)
           (when (>= angle 672)
             (queue-panorama-fade! view 203248 index)
             (let ((address (rom-u32 program (+ 203960 (* 4 index)))))
               (when (positive? address)
                 (let ((road (- address 1048576)))
                   (setf! view 'lane-palette (- (rom-u32 data road) 1048576))
                   (queue-palette-fades! view (+ road 4) #t))))
             (select-panorama-pages! view turn program 1)
             (setf! turn 'phase 'returning)))
          ((or (eq? phase 'returning) (eq? phase 'destination))
           (when (eq? phase 'returning)
             (schedule-panorama-effects! view (if (< index 42) (ref program (+ 59455 index))
                                                  (+ 31 (- index 42))) #f)
             (setf! turn 'phase 'destination))
           (when (<= angle 352)
             (start-destination-fade! view index)
             (select-panorama-pages! view turn program 2)
             (setf! turn 'phase 'settling)))
          ((eq? phase 'settling)
           (when (<= angle 96)
             (select-panorama-pages! view turn program 3)
             (setf! turn 'phase 'straight)))
          ((zero? angle)
           (setf! view 'turn #f)
           (start-panorama-animation! view index)))))

(define (step-panorama! view yaw)
  (let ((turn (ref view 'turn)))
    (when turn (step-panorama-turn! view turn yaw)))
  (when (ref view 'animation) (step-panorama-animation! view (ref view 'animation)))
  (step-panorama-cycles! view)
  (unless (null? (ref view 'fades))
    (setf! view 'fades (step-palette-fades! view (ref view 'fades)))))
