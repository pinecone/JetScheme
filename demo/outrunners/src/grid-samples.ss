(include "grid.ss")

;; One camera ring per output. Records are exchanged separately: local
;; loopback copies both at 0xeab3, not at the end of either driver's turn.
;; +0x5f is independent of the sprite fields (see 0x78e3).
(define GridRecord (struct 'GridRecord '(slot reference ready? car launch)))
;; Presence records +0x5d, independently of speed and +0x5f.
;; effect: 0 = none, 1 = wheelspin smoke (0xab68), 3 = skid (0xa558), 5 = off-road dust (0xb8cc), 11 = shift exhaust (0xa3b2).
(define GridLaunch (struct 'GridLaunch '(speed steering progress spinning? accelerating? effect sliding? loss wheel)))
;; Local camera state is not part of the received packet.
(define GridFeedback (struct 'GridFeedback '(speed distance pitch vertical height)))
(define (initial-grid-feedback) (GridFeedback 0 0 0 0 0))
(define GridSamples
  (struct 'GridSamples '(slots cursor approach elapsed cue-index body frame steering-frame spin-delay crash-active? feedback demo? fork-pitch fork-distance)))
(define GridPass (struct 'GridPass '(projection-slot camera shot received outgoing cue)))

;; 0x3671 clears the slots but not the cursor. #f in a slot means that
;; the projection reads zeros, not that it should use the live camera.
(define (make-grid-samples cursor skip?)
  (unless (and (integer? cursor) (<= 0 cursor) (< cursor 8))
    (error "Invalid OutRunners camera cursor"))
  ;; Start at 0x148d0 so the horn and crowd play only at launch, not on grid load.
  (GridSamples (make-vector 8 #f) cursor (if skip? 0 80) #f (if skip? #f 84176) #f 0 0 0 #f (initial-grid-feedback) skip? 0 0))

;; 0x8170..0x8192 and 0x751d..0x7529: lock body to a crash/goal animation list.
(define (begin-grid-crash! samples roms body)
  (let* ((program (ref roms 'program))
         (base (rom-u32 program (+ 213304 (* 4 body))))
         (delay (if (< base 1048576) (ref program base)
                    (ref (ref roms 'data) (- base 1048576)))))
    (setf! samples 'body body)
    (setf! samples 'frame 0)
    (setf! samples 'spin-delay delay)
    (setf! samples 'crash-active? #t)))

;; 0x33a1 installs 0x146dc before the walk. The first call initializes
;; both dispatches. Only subsequent calls change the NEXT camera target.
;; The byte at 0x148cc is an absolute count, not a delay between cues.
(define (advance-grid-countdown! samples program ready?)
  (let ((index (ref samples 'cue-index)) (elapsed (ref samples 'elapsed)))
    (cond ((and (not index) (not (ref samples 'demo?))) #f)
          ((not elapsed)
           (when ready? (setf! samples 'elapsed 0))
           #f)
          (else
           (setf! samples 'elapsed (+ elapsed 1))
           (when (positive? (ref samples 'approach))
             (setf! samples 'approach (- (ref samples 'approach) 1)))
           (and index (>= (+ elapsed 1) (ref program index))
                (begin
                  (setf! samples 'cue-index (and (positive? (ref program (+ index 2))) (+ index 2)))
                  (ref program (+ index 1))))))))

;; 0x7bd6..0x7beb sets +0x145 independently of the filtered response.
;; 0x7a8a: wheelspin body (0x956c) requires force > 0 (r20:94) AND slipping? (r23:65).
;; 0xa3b2 (shift exhaust = 11), 0xab68 (wheelspin = 1), 0xa558 (skid = 3), 0xb8cc (off-road dust = 5).
(define (grid-launch vehicle position previous off-road?)
  (let* ((speed (ref vehicle 'speed))
         (spin? (and (positive? (ref vehicle 'force)) (ref vehicle 'slipping?)))
         (effect (cond ((and (positive? speed) (positive? (ref vehicle 'shift-ticks))) 11)
                       (spin? 1)
                       ((ref vehicle 'sliding?) 3)
                       ((and (positive? speed) off-road?) 5)
                       (else 0))))
    (GridLaunch speed (ref vehicle 'steering) (quotient (ref position 'progress) 256) spin?
                (and (not spin?) (< (signed-half (- (ref previous 'speed) speed)) -160)) effect
                (ref vehicle 'sliding?) (ref vehicle 'loss) (ref vehicle 'wheel))))

;; 0x7b97 normal path. Both multipliers at 0x7c40/48 are one. The
;; steering calculation ends at 0x7cba without storing +0x106.
;; 0x7bba: crashing (bit 2) forces acceleration/brake force to 0.
(define (grid-feedback previous motion braking? height crashing?)
  (let* ((speed (ref motion 'speed)) (delta (signed-half (- (ref previous 'speed) speed)))
         (force (cond (crashing? 0)
                      ((ref motion 'accelerating?) delta)
                      ((and braking? (> delta 288)) (- delta 288)) (else 0)))
         (prior (ref previous 'distance)) (error-term (- (quotient force 5) prior))
         (step (if (<= 1 error-term 7) 1 (floor (/ error-term 8))))
         (response (min 24 (max -256 (+ prior (min 6 (max -32 step))))))
         (rise (- height (ref previous 'height))) (vertical (ref previous 'vertical))
         ;; 0x7cc8 adds 12 before the negative test, then subtracts 12.
         (target (if (< rise -12) (+ rise 12) rise))
         (difference (signed-half (- target vertical)))
         (next (cond ((<= -12 rise 0) (quotient (* 3 vertical) 4))
                     ((zero? difference) vertical)
                     (else (+ vertical (floor (/ difference 4)) (if (< rise -12) 1 0))))))
    (GridFeedback speed response response (min 8 (max -8 next)) height)))

;; Supply the record visible at +0x20 and steering at +0x96.
;; A cleared record has slot and reference zero and no published car.
(define (sample-grid! samples roms window position car received steering launch braking?)
  (let* ((initial? (not (ref samples 'body)))
         (program (ref roms 'program)) (slots (ref samples 'slots))
         (before (ref samples 'feedback))
         (crashing? (ref samples 'crash-active?))
         (after (if launch (grid-feedback before launch braking? (ref position 'y) crashing?) before))
         ;; 0xa89e combines the fork and force offsets before the approach.
         (distance (max -192 (min 48 (+ (ref before 'distance) (ref samples 'fork-distance)))))
         (lift (ref samples 'fork-pitch))
         (live (grid-camera-shot roms window position car (ref samples 'approach) distance
                                 (+ lift (ref before 'pitch)) (+ lift (ref after 'pitch)) (ref before 'vertical)))
         (write (modulo (+ (ref samples 'cursor) 1) 8))
         (read (ref received 'slot))
         ;; 0x72b7 projects before 0x72f1. Updates project after 0x7383.
         (selected (cond (initial? #f) ((= write read) live) (else (ref slots read))))
         (camera (if selected (ref selected 'camera) (RoadCamera 0 0 0 0 0 0)))
         ;; 0x7832 restores pitch, but +0x30 (panorama grade) stays live.
         (shot (and selected
                    (GridShot camera (ref live 'near) (ref live 'far) (ref live 'horizon)
                              (ref camera 'yaw) (ref live 'pitch) (ref selected 'origin))))
         (pitch (if initial? (ref (ref live 'camera) 'pitch) (ref camera 'pitch)))
         (sliding? (and (not crashing?) launch (ref launch 'sliding?)))
         (spin? (and (not crashing?) (not sliding?) launch (ref launch 'spinning?)))
         (body (cond (crashing? (ref samples 'body))
                     (sliding? (grid-slide-body-number program car pitch (ref received 'reference)
                                                       (ref launch 'loss) (ref launch 'wheel)))
                     (else (grid-body-number program car pitch (ref received 'reference) spin?))))
         ;; 0x7a7e: while crashing (bit 2 set), skip normal/spin selection and
         ;; advance crash body via 0xf579 until 0 terminator clears crash-active?.
         (changed? (and (not crashing?) (not (eqv? body (ref samples 'body)))))
         (steered (if (or crashing? sliding? spin?) (ref samples 'steering-frame)
                      (grid-steering-frame program (if initial? 0 steering) (ref samples 'steering-frame))))
         (anim? (or crashing? sliding? spin?))
         (base (if anim? (rom-u32 program (+ 213304 (* 4 body))) 0))
         (delay (if anim? (if (< base 1048576) (ref program base)
                              (ref (ref roms 'data) (- base 1048576))) 0))
         (left (if changed? delay (ref samples 'spin-delay)))
         (next-ptr (if (and anim? (not changed?) (= left 1))
                       (let ((offset (+ 4 (* (+ (ref samples 'frame) 1) 4))))
                         (if (< base 1048576)
                             (rom-u32 program (+ base offset))
                             (rom-u32 (ref roms 'data) (+ (- base 1048576) offset))))
                       1))
         (crash-done? (and crashing? (zero? next-ptr)))
         (frame (if anim?
                    (if changed? 0
                        (if (= left 1)
                            (cond ((zero? next-ptr) (ref samples 'frame))
                                  ((= next-ptr 4294967295) 0)
                                  (else (+ (ref samples 'frame) 1)))
                            (ref samples 'frame)))
                    steered))
         ;; 0x72eb selects before publishing; 0x7398 selects afterwards.
         (outgoing
          (GridRecord write
                      (if initial? 0 (ref (road-point window (ref position 'course-distance)) 'slope))
                      #t (grid-car position car (if initial? body (ref samples 'body))
                                   (if initial? frame (ref samples 'frame))) launch)))
    ;; 0x72b1 extends beyond the initial projection range before the
    ;; scenery dispatcher can read the generated section index.
    (when initial?
      (unless (eq? 'ready (extend-road! window (road-generation-end position)))
        (error "Incomplete OutRunners starting road")))
    (setf! samples 'feedback after)
    (setf! slots write live)
    (setf! samples 'cursor write)
    (setf! samples 'body body)
    (setf! samples 'frame frame)
    (setf! samples 'steering-frame steered)
    (when crash-done? (setf! samples 'crash-active? #f))
    (setf! samples 'spin-delay (if (or (not anim?) (= left 1)) delay (- left 1)))
    (GridPass (if initial? 0 read) camera shot received outgoing
              (and (not initial?) (advance-grid-countdown! samples program (ref received 'ready?))))))

;; 0x16d88 initializes the road without scanning. Start these writes on
;; the next call (0x16d96). The four row tables belong to one output;
;; the phase in bits 2..3 of r24+0x205 is shared by both outputs.
(define GridRoad (struct 'GridRoad '(tables previous current midpoint tag-distance tag tag-lock lane-faded?)))

(define (make-grid-road)
  (GridRoad (make-vector 4 #f) (make-road-profile) (make-road-profile) (make-road-profile) 0 0 30 #f))

(define (write-grid-road! road renderer window shot phase)
  (let ((tables (ref road 'tables)) (previous (ref road 'previous))
        (current (ref road 'current)) (midpoint (ref road 'midpoint))
        (view (ref renderer 'view)))
    (define (table ahead)
      (let ((index (modulo (+ phase ahead) 4)))
        (unless (ref tables index) (setf! tables index (make-road-rows)))
        (ref tables index)))
    ;; 0x16f76 and 0x170fd: current at phase+2, midpoint at phase+1.
    ;; 0x16daa..0x16e89: the lane count survives zero-width markers.
    (let ((limit (scan-grid-road! renderer window shot current (table 2))))
      (let ((lanes (ref current 'lanes)) (layer (ref view 'road)))
        (cond ((and (zero? lanes) (not (ref road 'lane-faded?)))
               (setf! road 'lane-faded? #t)
               (queue-palette-fades! view (ref view 'lane-palette) #t))
              ((and (positive? lanes) (ref road 'lane-faded?))
               (setf! layer 'lanes lanes)
               (setf! road 'lane-faded? #f)
               (queue-palette-fades! view (ref view 'lane-palette) #f)))
        (setf! layer 'pages (road-pages layer (table 2) (ref layer 'lanes)))
        ;; 0x16dfd counts advances of the first visible point, not parked
        ;; walks or repeated projections of a point during suspension travel.
        (when (> (ref current 'first) (ref road 'tag-distance))
          (setf! road 'tag-distance (ref current 'first))
          (let ((tag (ref current 'tag)) (previous-tag (ref road 'tag)))
            (setf! road 'tag tag)
            (cond ((positive? (ref road 'tag-lock))
                   (setf! road 'tag-lock (- (ref road 'tag-lock) 1)))
                  ((= tag previous-tag) #f)
                  ((or (= tag 4) (= tag 5))
                   (begin-panorama-turn! view (+ 42 (ref (ref window 'section) 'number)) (- tag 4)))
                  (else (apply-road-tag! layer tag)))))
        (step-road-layer! layer))
      (when (positive? (ref previous 'count))
        (blend-road-profiles! midpoint current previous)
        (scan-road! (table 1) midpoint))
      (setf! road 'previous current)
      (setf! road 'current previous)
      (step-panorama! view (ref shot 'yaw))
      (grid-background-scroll view shot limit))))

;; 0x3f6c9..0x3f716 interpolates the OTHER panorama in packed words.
;; With zero fractional halves, the signed difference wraps at 10/9 bits.
(define (grid-mid-scroll previous current)
  (define (mid field period)
    (let* ((base (ref current field)) (half (* 0.5 period))
           (raw (+ (- (ref previous field) base) half))
           (wrapped (- raw (* period (floor (/ raw period)))))
           (delta (- wrapped half))
           (res (+ base (* 0.5 delta))))
      (- res (* period (floor (/ res period))))))
  (BackgroundScroll (mid 'x 1024.0) (mid 'y 512.0)))

;; 0x3f595 / 0xf602 / 0xf774 for output 0: two double-buffered
;; (primary, companion) pairs (0x404000/0x407000 and 0x40a000/0x40d000).
;; VBLANK A stores the walk's pair, publishes companion, and flips flag.
;; VBLANK B publishes the just-written primary without flipping flag.
(define GridLists (struct 'GridLists '(flag buffers)))

(define (make-grid-lists)
  (GridLists 0 (make-vector 4 #f)))

(define (publish-walk-lists! lists primary companion)
  (let* ((flag (ref lists 'flag)) (buffers (ref lists 'buffers)) (slot (* 2 flag)))
    (setf! buffers slot primary)
    (setf! buffers (+ slot 1) companion)
    (setf! lists 'flag (- 1 flag))
    companion))

(define (publish-idle-lists! lists)
  (let* ((written (- 1 (ref lists 'flag))) (buffers (ref lists 'buffers)))
    (ref buffers (* 2 written))))
