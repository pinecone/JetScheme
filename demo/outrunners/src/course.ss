;; Japan 0x3cc00: the directory indexes road sections, not complete routes.
;; Fork arms have their own geometry before they join the next section.
(define RoadSpan (struct 'RoadSpan '(length rise turn lanes tag reset-heading? reset-slope?)))
(define RoadPath (struct 'RoadPath '(spans exits destination finish)))
(define RoadSection (struct 'RoadSection '(stage number path)))
(define RoadPoint (struct 'RoadPoint '(heading slope width x y z lanes tag)))

;; 0x10110 stores both widths. Projection needs the low bit lost here.
(define (road-half-width point) (quotient (ref point 'width) 2))

(define (section-address program section)
  (unless (and (<= 0 section) (< section 32)) (error "Invalid OutRunners section"))
  (rom-u32 program (+ 248832 (* 4 section))))

(define (read-road-path program start destination)
  ;; 0x10149..0x102cd. Decode commands at load time. A finish marker
  ;; precedes the run-out, so it is a span boundary, not the path end.
  (let ((spans (vector)))
    (define (read-arm offset side)
      (let ((next (ref program (+ offset 2 side)))
            (address (rom-u32 program (+ offset 4 (* side 4)))))
        (read-road-path program address next)))
    (let loop ((offset start) (reset-heading? #f) (reset-slope? #f) (finish #f))
      (let ((length (signed-half (rom-u16 program offset))))
        (cond
          ((positive? length)
           (vector-push! spans
             (RoadSpan length (rom-i8 program (+ offset 2)) (rom-i8 program (+ offset 3))
                       (ref program (+ offset 4)) (ref program (+ offset 5))
                       reset-heading? reset-slope?))
           (loop (+ offset 6) #f #f finish))
          ((= length -5) (loop (+ offset 6) #t reset-slope? finish))
          ((= length -3) (loop (+ offset 6) reset-heading? #t finish))
          ((= length -6) (loop (+ offset 2) reset-heading? reset-slope? (vector-length spans)))
          ((and (= length -2) (not destination))
           (RoadPath spans (vector (read-arm offset 0) (read-arm offset 1)) #f finish))
          ((and (= length -1) destination)
           (unless (= (rom-u32 program (+ offset 2)) (section-address program destination))
             (error "OutRunners fork destination mismatch"))
           (RoadPath spans #f destination finish))
          ((and (zero? length) (not destination)) (RoadPath spans #f #f finish))
          (else (error "Invalid OutRunners road path")))))))

(define (read-course program)
  (let ((sections (make-vector 32 #f)))
    (let loop ((index 0))
      (when (< index 32)
        (let ((start (section-address program index)))
          (unless (= (signed-half (rom-u16 program start)) -4)
            (error "Missing OutRunners section header"))
          ;; Entry 31 names section 30. The header, not the directory
          ;; index, supplies the number seen by the other race objects.
          (setf! sections index
                 (RoadSection (ref program (+ start 2)) (ref program (+ start 3))
                              (read-road-path program (+ start 4) #f))))
        (loop (+ index 1))))
    sections))

(define (road-sine data angle)
  (signed-half (rom-u16 data (+ 3072 (* 2 (bitwise-and angle 4095))))))

(define (road-cosine data angle)
  (signed-half (rom-u16 data (+ 5120 (* 2 (bitwise-and angle 4095))))))

;; Generated distance is ahead of the player. The writer owns the path
;; cursor, including a pending fork; readers only see completed points.
(define RoadWindow
  (struct 'RoadWindow '(data sections points section section-start path span remaining
                        generated heading slope width width-step x y z finish)))

;; A point is borrowed until its slot is reused 512 samples later.
(define (road-point window distance)
  (let ((end (ref window 'generated)))
    (unless (and (>= distance 0) (< distance end) (<= (- end distance) 512))
      (error "OutRunners road sample outside the current window"))
    (ref (ref window 'points) (bitwise-and distance 511))))

(define (road-span window)
  (ref (ref (ref window 'path) 'spans) (ref window 'span)))

(define (begin-road-span! window)
  (let* ((span (road-span window))
         (target (* 176 (ref span 'lanes))))
    (when (ref span 'reset-heading?) (setf! window 'heading 0))
    (when (ref span 'reset-slope?) (setf! window 'slope 0))
    (setf! window 'remaining (ref span 'length))
    (setf! window 'width-step (floor (/ (- target (ref window 'width)) 64)))))

(define (next-road-span! window)
  (let* ((path (ref window 'path)) (index (ref window 'span))
         (destination (ref path 'destination)))
    (cond ((< index (vector-length (ref path 'spans)))
           (when (eqv? (ref path 'finish) index)
             (setf! window 'finish (ref window 'generated)))
           (begin-road-span! window)
           'ready)
          (destination
           (let ((section (ref (ref window 'sections) destination)))
             (setf! window 'section section)
             (setf! window 'section-start (ref window 'generated))
             (setf! window 'path (ref section 'path))
             (setf! window 'span 0)
             (next-road-span! window)))
          ((ref path 'exits) 'fork)
          (else 'end))))

(define (choose-road! window side)
  (let* ((path (ref window 'path)) (exits (ref path 'exits)))
    (unless (and exits (= (ref window 'span) (vector-length (ref path 'spans)))
                 (zero? (ref window 'remaining)) (or (= side 0) (= side 1)))
      (error "No matching OutRunners fork"))
    (let ((arm (ref exits side)))
      (setf! window 'path arm)
      (setf! window 'span 0)
      (ref arm 'destination))))

;; 0xde62..0xde6e extracts bit 15 of the lateral coordinate from the
;; selected driver's sample. Exactly centered takes the first arm.
(define (road-side lateral) (if (negative? lateral) 1 0))

(define (road-coordinate value)
  (- (modulo (+ value 2147483648) 4294967296) 2147483648))

;; 0xffe4..0x10148. Integrate before emitting each point. Coordinates
;; retain eight fractional bits between points, including on a reset of
;; the heading. Lane count is zero while the width is changing.
(define (generate-road-point! window)
  (let* ((span (road-span window))
         (data (ref window 'data))
         (heading (modulo (+ (ref window 'heading) (ref span 'turn)) 4096))
         (slope (modulo (+ (ref window 'slope) (ref span 'rise)) 4096))
         (run (road-cosine data slope))
         (target (* 176 (ref span 'lanes)))
         (step (ref window 'width-step))
         (proposed (+ (ref window 'width) step))
         (width (cond ((negative? step) (max target proposed))
                      ((positive? step) (min target proposed))
                      (else (ref window 'width))))
         (horizontal (floor (/ (* (road-sine data heading) run) 8192)))
         (vertical (* -2 (road-sine data slope)))
         (depth (floor (/ (* (road-cosine data heading) run) 8192)))
         (x (road-coordinate (+ (ref window 'x) horizontal)))
         (y (road-coordinate (+ (ref window 'y) vertical)))
         (z (road-coordinate (+ (ref window 'z) depth)))
         (index (ref window 'generated))
         (point (ref (ref window 'points) (bitwise-and index 511))))
    (setf! window 'heading heading)
    (setf! window 'slope slope)
    (setf! window 'width width)
    (setf! window 'x x)
    (setf! window 'y y)
    (setf! window 'z z)
    (setf! point 'heading heading)
    (setf! point 'slope slope)
    (setf! point 'width width)
    (setf! point 'x (floor (/ x 256)))
    (setf! point 'y (floor (/ y 256)))
    (setf! point 'z (floor (/ z 256)))
    (setf! point 'lanes (if (or (zero? step) (= width target)) (ref span 'lanes) 0))
    (setf! point 'tag (ref span 'tag))
    (setf! window 'generated (+ index 1))
    (setf! window 'remaining (- (ref window 'remaining) 1))
    (when (zero? (ref window 'remaining))
      (setf! window 'span (+ (ref window 'span) 1)))))

(define (extend-road! window end)
  (let loop ()
    (cond ((>= (ref window 'generated) end) 'ready)
          ((positive? (ref window 'remaining)) (generate-road-point! window) (loop))
          (else (let ((status (next-road-span! window)))
                  (if (eq? status 'ready) (loop) status))))))

;; Pre-generate visual lookahead up to end without crossing a section
;; boundary, finish span, or undecided fork.
(define (extend-road-same-section! window end)
  (let loop ()
    (cond ((>= (ref window 'generated) end) 'ready)
          ((positive? (ref window 'remaining)) (generate-road-point! window) (loop))
          (else
           (let* ((path (ref window 'path)) (index (ref window 'span)))
             (if (and (< index (vector-length (ref path 'spans)))
                      (not (eqv? (ref path 'finish) index)))
                 (begin (begin-road-span! window) (loop))
                 'ready))))))

;; Advance simulation up to sim-end (triggering section/fork/end at the
;; original distance), then pre-generate visual lookahead up to visual-end
;; within the current section.
(define (extend-road-visual! window sim-end visual-end)
  (let ((status (extend-road! window sim-end)))
    (if (eq? status 'ready)
        (begin
          (extend-road-same-section! window visual-end)
          'ready)
        status)))

(define (make-road-window roms sections index entrants)
  (unless (and (integer? entrants) (<= 1 entrants) (<= entrants 8))
    (error "Invalid OutRunners entrant count"))
  (let* ((section (ref sections index)) (path (ref section 'path))
         (width (* 176 (ref (ref (ref path 'spans) 0) 'lanes)))
         (points (make-vector 512 #f))
         (window (RoadWindow (ref roms 'data) sections points
                             section 0 path 0 0 0 0 0 width 0 0 0 0 #f))
         (program (ref roms 'program))
         (ranges (rom-u32 program 69172))
         (initial (quotient (rom-u16 program (+ ranges (* entrants 2))) 128)))
    (let allocate ((slot 0))
      (when (< slot 512)
        (setf! points slot (RoadPoint 0 0 0 0 0 0 0 0))
        (allocate (+ slot 1))))
    (extend-road-visual! window initial 392)
    window))
