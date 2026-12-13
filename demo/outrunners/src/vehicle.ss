(define Gear (struct 'Gear '(ratio drive)))
(define CarTuning
  (struct 'CarTuning '(gears steering brake-scale slip-start slip-end slip-drive
                      turn-limit turn-loss off-road-drag half-width)))
(define Vehicle
  (struct 'Vehicle '(tuning gear speed revs slipping? shift-ticks steering turn force sliding? loss wheel)))

;; Japan 0xa2b6..0xa303. Each gear has its own piecewise drive curve.
;; Divide the 16.16 slope once, truncating toward zero. Interpolating
;; each sample independently changes the low bits on descending spans.
(define (read-gears program variant)
  (let* ((ratios (rom-u32 program (+ 45752 (* 4 variant))))
         (count (+ 1 (ref program ratios)))
         (gears (make-vector count #f)))
    (let next-gear ((gear 0) (start (rom-u32 program (+ 45868 (* 4 variant)))))
      (when (< gear count)
        (let ((drive (make-vector 256 0))
              (ratio (ref program (+ ratios 1 gear))))
          (unless (and (> ratio 0) (zero? (rom-u16 program start)))
            (error "Invalid OutRunners gear data"))
          (let span ((offset start))
            (let* ((low (rom-u16 program offset))
                   (high (rom-u16 program (+ offset 4)))
                   (first (rom-u16 program (+ offset 2)))
                   (last (rom-u16 program (+ offset 6))))
              (unless (and (< low high) (<= high 256))
                (error "Invalid OutRunners drive curve"))
              (let ((step (quotient (* (- last first) 65536) (- high low))))
                (let fill ((bin low) (value (* first 65536)))
                  (when (< bin high)
                    (setf! drive bin (quotient value 65536))
                    (fill (+ bin 1) (+ value step)))))
              (if (< high 256)
                  (span (+ offset 4))
                  (begin
                    (unless (= (rom-u32 program (+ offset 8)) 4294967295)
                      (error "Missing OutRunners gear terminator"))
                    (setf! gears gear (Gear ratio drive))
                    (next-gear (+ gear 1) (+ offset 12)))))))))
    gears))

;; Japan 0xa278. The 40-byte handling records are per car, while the
;; ratio and curve directories have separate automatic and manual entries.
(define (car-tuning program car manual?)
  (unless (and (integer? car) (>= car 0) (< car 8)) (error "Invalid OutRunners car"))
  (let* ((record (rom-u32 program (+ 45112 (* 4 car))))
         (wheel (rom-u32 program record))
         (steering (make-vector 32 0)))
    (let loop ((index 0))
      (when (< index 32)
        (setf! steering index (quotient (* 20 (rom-i8 program (+ wheel index))) 16))
        (loop (+ index 1))))
    (CarTuning (read-gears program (+ (* car 2) (if manual? 1 0)))
               steering (signed-half (rom-u16 program (+ record 28)))
               (rom-u32 program (+ record 12)) (rom-u32 program (+ record 16))
               (rom-u32 program (+ record 20)) (rom-u32 program (+ record 32))
               (rom-u32 program (+ record 36)) (rom-u32 program (+ record 8))
               (rom-u16 program (+ record 26)))))

(define (make-vehicle tuning)
  (Vehicle tuning 0 0 0 #f 0 0 0 0 #f 0 128))

;; 0xc3c4..0xc43d. Both edges can occur in one sample. Downshift
;; evaluates the ratio after the upshift and before changing gear again.
(define (shift-gear! vehicle pressed)
  (let* ((gears (ref (ref vehicle 'tuning) 'gears))
         (gear (ref vehicle 'gear))
         (revs (ref vehicle 'revs)))
    (when (positive? (ref vehicle 'shift-ticks))
      (setf! vehicle 'shift-ticks (- (ref vehicle 'shift-ticks) 1)))
    (when (and (not (zero? (bitwise-and pressed 16))) (< (+ gear 1) (vector-length gears)))
      (set! gear (+ gear 1))
      (when (>= revs 61440) (setf! vehicle 'shift-ticks 30)))
    (when (and (not (zero? (bitwise-and pressed 32))) (positive? gear))
      (let ((ratio (ref (ref gears gear) 'ratio)))
        (set! gear (- gear 1))
        (when (>= (quotient (* revs ratio) (ref (ref gears gear) 'ratio)) 65535)
          (setf! vehicle 'shift-ticks 30))))
    (setf! vehicle 'gear gear)))

;; 0xa40f..0xa46a. Only a nonzero mapped brake suppresses throttle.
;; The first shift rounds negative products down, unlike signed DIVW.
(define (drive-force program tuning gear speed accelerator brake grade-force off-road?)
  (let* ((braking (ref program (+ 44855 brake)))
         (pedal (rom-i8 program (+ 44599 (if (zero? braking) accelerator 0))))
         (drive (ref (ref gear 'drive) (quotient speed 256)))
         (drag (quotient (* speed speed) 65536))
         (resistance (if off-road? (quotient (* drag (ref tuning 'off-road-drag)) 16) drag)))
    (floor (/ (- (+ grade-force (* braking (ref tuning 'brake-scale))
                     (floor (/ (* drive pedal) 64)))
                  resistance 6144)
              64))))

;; The original adds the sign of the delta after division. A one-unit
;; difference must not leave speed, steering or engine revs stuck.
(define (approach value target divisor)
  (let ((delta (- target value)))
    (if (zero? delta) value
        (+ value (quotient delta divisor) (if (negative? delta) -1 1)))))

;; 0xaac9..0xad27. The cap comes from the gear ratio. The two paths
;; share the speed calculation but have different rev response times.
(define (update-engine! vehicle gear force accelerator speed-offset)
  (let* ((tuning (ref vehicle 'tuning))
         (ratio (ref gear 'ratio))
         (speed (ref vehicle 'speed))
         (slip? (ref vehicle 'slipping?))
         (spin? (>= force (ref tuning (if slip? 'slip-end 'slip-start))))
         (lock? (and (positive? speed) (<= force (if slip? -1152 -896))))
         (base (max 0 (+ speed speed-offset)))
         (limit (quotient (* ratio 65535) 256))
         (target (max 0 (+ base (if spin? (ref tuning 'slip-drive) force))))
         (next (if (> target limit)
                   (min 65535 (approach base limit 30))
                   (approach base target 2)))
         (revs (if (zero? next) (* accelerator 256) (quotient (* next 256) ratio)))
         (slow? (and (positive? next) (or spin? lock?))))
    (setf! vehicle 'force force)
    (setf! vehicle 'slipping? (or spin? lock?))
    (setf! vehicle 'speed next)
    (setf! vehicle 'revs (min 65535 (approach (ref vehicle 'revs) revs (if slow? 10 3))))))

;; Japan 0xa482..0xa4d4. The wheel table has two center bins.
(define (wheel-response tuning wheel speed)
  (let ((turn (ref (ref tuning 'steering) (quotient wheel 8))))
    (cond ((<= speed 8192) (quotient (* turn speed) 16384))
          ((<= speed 40960) (quotient (* turn (+ speed 24576)) 65536))
          (else turn))))

(define (steer-vehicle! vehicle wheel bend smooth?)
  (let* ((tuning (ref vehicle 'tuning))
         (speed (ref vehicle 'speed))
         (turn (wheel-response tuning wheel speed))
         (load (* speed turn))
         (threshold (ref tuning 'turn-limit))
         (sliding? (>= (abs load) threshold))
         ;; 0xa521..0xa534: negates threshold on the negative side before subtracting.
         (excess (if (negative? load) (+ load threshold) (- load threshold)))
         (loss (if sliding? (quotient (* excess (ref tuning 'turn-loss)) -4194304) 0))
         (target (+ turn bend loss))
         (previous (ref vehicle 'steering)))
    (setf! vehicle 'turn turn)
    (setf! vehicle 'sliding? sliding?)
    (setf! vehicle 'loss loss)
    (setf! vehicle 'wheel wheel)
    (setf! vehicle 'steering
           (if (or sliding? (not smooth?)) target (approach previous target 4)))))
