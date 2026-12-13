(include "input.ss")
(include "vehicle.ss")
(include "course.ss")

;; Distance starts at zero for every driver. Course distance includes the
;; starting grid offset and indexes the road independently of other cars.
(define CoursePosition
  (struct 'CoursePosition '(distance course-distance progress lateral boost
                           heading previous-heading x y z)))
(define DrivingEffects
  (struct 'DrivingEffects '(gap off-road? speed-offset lateral-offset reduced-bend? smooth?)))

(define (course-start window distance course-distance lateral)
  (let ((point (road-point window course-distance)))
    (CoursePosition distance course-distance 0 lateral 0
                    (ref point 'heading) (ref point 'heading)
                    (ref point 'x) (ref point 'y) (ref point 'z))))

;; 0x71f0..0x725b: single-entrant starting grid (row 0, slot 0: depth +0, lateral 0).
(define (starting-position program window)
  (let* ((lateral-table (rom-u32 program 37656))
         (depth-table (rom-u32 program 37944))
         (depth (+ 16 (signed-half (rom-u16 program depth-table))))
         (lateral (signed-half (rom-u16 program lateral-table))))
    ;; 0x72a8 places the car before the first driving update.
    (let ((position (course-start window 0 depth lateral)))
      (place-on-road! position (ref window 'data) (road-point window depth)
                      (road-point window (+ depth 1)) 0 128)
      position)))

;; 0x12318 reduces the vector to one octant. 0xa600 only uses the
;; cosine, so the sign of the lateral component drops out here.
(define (forward-speed data speed steering)
  (let* ((side (* 256 (abs steering)))
         (major (max side speed))
         (minor (min side speed)))
    (if (zero? major)
        0
        (let* ((ratio (quotient (+ (* minor 1024) (quotient major 2)) major))
               (angle (rom-u16 data (+ 13312 (* ratio 2))))
               (heading (if (> side speed) (- 1024 angle) angle)))
          (quotient (* speed (road-cosine data heading)) 16384)))))

;; 0xa4d5: the multiplication wraps at 16 bits before the signed divide.
(define (road-bend position reduced?)
  (let* ((change (- (ref position 'previous-heading) (ref position 'heading)))
         (bend (quotient (signed-half (* 512 change)) 256)))
    (quotient (* 256 (if reduced? (floor (/ bend 16)) bend)) (+ (ref position 'boost) 256))))

;; 0xa842..0xa89c: interpolate as signed 12-bit headings in quadrants
;; zero and three so that crossing north does not pass through south.
(define (interpolate-heading start end fraction length reference)
  (let* ((wrap? (or (< reference 1024) (>= reference 3072)))
         (first (* 16 start))
         (last (* 16 end))
         (weighted (+ (* (- length fraction) (if wrap? (signed-half first) first))
                      (* fraction (if wrap? (signed-half last) last)))))
    (modulo (floor (/ (quotient weighted length) 16)) 4096)))

(define (road-heading current next fraction length)
  (interpolate-heading (ref current 'heading) (ref next 'heading) fraction length (ref current 'heading)))

;; 0xa626: the catch-up term moves by one per tick, even if the gap
;; changes suddenly. A disabled adjustment leaves the previous value intact.
(define (course-step! position speed gap)
  (if gap
      (let* ((target (max 0 (- (min 32 (signed-half gap)) 1)))
             (boost (ref position 'boost))
             (next (cond ((< boost target) (+ boost 1))
                         ((> boost target) (- boost 1))
                         (else boost))))
        (setf! position 'boost next)
        (+ speed (quotient (* next speed) 128)))
      speed))

;; 0xa698..0xa6dd: SHA followed by ADDC rounds using the last bit
;; shifted out. Do not round the within-segment remainder on crossing.
(define (segment-length data current next lateral)
  (let* ((angle (- (ref current 'heading) (ref next 'heading)))
         (correction (* lateral (road-sine data angle))))
    (+ 32768 (floor (/ (+ correction 32) 64)))))

;; 0xa7cc..0xa835 calls the rotation at 0x104f6 with zero vertical
;; displacement. Its two shifts round separately. Height instead comes
;; from interpolation between road points, before suspension offsets.
(define (place-on-road! position data current next fraction length)
  (let* ((heading (ref current 'heading))
         (sine (road-sine data heading))
         (cosine (road-cosine data heading))
         (pitch (road-cosine data (ref current 'slope)))
         (side (* 128 (ref position 'lateral)))
         (ahead (* 128 fraction))
         (across (floor (/ (* ahead sine) 16384)))
         (along (floor (/ (* ahead cosine) 16384)))
         (x (floor (/ (+ (* side cosine) (* across pitch)) 16384)))
         (z (floor (/ (- (* along pitch) (* side sine)) 16384)))
         (y (quotient (+ (* (ref current 'y) (- length fraction))
                         (* (ref next 'y) fraction)) length)))
    (setf! position 'x (+ (ref current 'x) (floor (/ x 128))))
    (setf! position 'y y)
    (setf! position 'z (+ (ref current 'z) (floor (/ z 128))))
    (setf! position 'previous-heading (ref position 'heading))
    (setf! position 'heading (road-heading current next fraction length))))

(define (advance-course! window position step steering lateral-offset)
  (let ((lateral (signed-half (+ (ref position 'lateral) steering lateral-offset)))
        (start (ref position 'course-distance)))
    (let loop ((index start) (progress (+ (ref position 'progress) step)))
      (let* ((current (road-point window index))
             (next (road-point window (+ index 1)))
             (length (segment-length (ref window 'data) current next lateral)))
        (when (< length 256) (error "Invalid OutRunners road segment length"))
        (if (>= progress length)
            (loop (+ index 1) (- progress length))
            (let ((limit (+ (road-half-width current) 96))
                  (crossings (- index start)))
              (setf! position 'course-distance index)
              (setf! position 'progress progress)
              (setf! position 'distance (+ (ref position 'distance) crossings))
              (setf! position 'lateral (min limit (max (- limit) lateral)))
              (place-on-road! position (ref window 'data) current next
                              (floor (/ progress 256)) (floor (/ length 256)))
              crossings))))))

;; 0xffab..0xffbc: (0x3000 + 0x400) >> 2 bytes, 32 bytes per point.
(define (road-generation-end position)
  (+ (ref position 'distance) 104))

;; Normal player-controlled driving. The caller supplies the road window,
;; effects from other objects and the gap sampled for this simulation tick.
(define (drive-tick! roms vehicle position input window effects)
  (move-driver! roms vehicle position input window effects)
  (extend-road! window (road-generation-end position)))

;; The cabinet inserts camera and record sampling before 0x7386.
(define (move-driver! roms vehicle position input window effects)
  (let* ((data (ref roms 'data))
         (point (road-point window (ref position 'course-distance)))
         (grade (floor (/ (road-sine data (ref point 'slope)) 2)))
         (tuning (ref vehicle 'tuning))
         (gear (ref (ref tuning 'gears) (ref vehicle 'gear)))
         (accelerator (ref input 'accelerator))
         (force (drive-force (ref roms 'program) tuning gear (ref vehicle 'speed)
                             accelerator (ref input 'brake) grade (ref effects 'off-road?)))
         (bend (road-bend position (ref effects 'reduced-bend?))))
    (update-engine! vehicle gear force accelerator (ref effects 'speed-offset))
    (steer-vehicle! vehicle (ref input 'wheel) bend (ref effects 'smooth?))
    (let* ((steering (ref vehicle 'steering))
           (forward (forward-speed data (ref vehicle 'speed) steering))
           (step (course-step! position forward (ref effects 'gap))))
      (advance-course! window position step steering (ref effects 'lateral-offset)))))
