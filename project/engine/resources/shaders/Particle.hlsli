static const int kMaxParticles = 1000000;
static const uint kMaxEmitters = 1000; // GPUParticle::kNumMaxEmitter と必ず一致させること
static const float kReferenceFPS = 60.0f; // 速度・減衰・ノイズ強度の調整基準。FrameRate::kReference と必ず一致させること

// エミッタータイプの定義
#define EMITTER_TYPE_SPHERE 0
#define EMITTER_TYPE_BOX 1
#define EMITTER_TYPE_TRIANGLE 2
#define EMITTER_TYPE_MESH 3

// スポーン位置種別 
#define SPAWN_INSIDE  0  // 中: 範囲内ランダム
#define SPAWN_SURFACE 1  // 外: 境界面上
#define SPAWN_EDGE    2  // 線: 頂点を繋ぐエッジ上

// パーティクル用ビットフラグ定数
#define PFLAG_USE_FORCE_FIELD  (1u << 0)
#define PFLAG_USE_CURL_NOISE       (1u << 1)
#define PFLAG_USE_DEPTH_COLLISION  (1u << 2)
#define PFLAG_SCALE_FADE           (1u << 3) // 寿命進行で scale を endScale に補間
#define PFLAG_ALPHA_FADE           (1u << 4) // 寿命進行で alpha を 1.0 → 0.0 に補間

// エミッター用ビットフラグ定数
#define EFLAG_ACTIVE           (1u << 0)
#define EFLAG_EMITTING         (1u << 1)
#define EFLAG_NORMALIZE        (1u << 2)
#define EFLAG_USE_FORCE_FIELD  (1u << 4)
#define EFLAG_TEMPORARY        (1u << 5)
#define EFLAG_USE_CURL_NOISE       (1u << 6)
#define EFLAG_USE_DEPTH_COLLISION  (1u << 7)
#define EFLAG_USE_SCALE_FADE       (1u << 8) // スケール縮小消滅
#define EFLAG_USE_ALPHA_FADE       (1u << 9) // alpha フェード (既定 ON、OFF で寿命中は不透明)
#define EFLAG_CONVERGE_TO_TARGET   (1u << 10) // Per-Emitter Target 収束
#define EFLAG_LOCK_TO_SPAWN        (1u << 11) // Per-Particle Spawn 拘束
#define EFLAG_BILLBOARD            (1u << 12) // ビルボード(カメラ追従)。OFF で particle.rotate に従う固定向き

// パラメータごとのランダム化フラグ
// randomFlags == 0 のときは旧来の「range != float2(0,0) ならランダム」自動判定にフォールバック
#define ERAND_SCALE_X   (1u << 0)
#define ERAND_SCALE_Y   (1u << 1)
#define ERAND_VEL_X     (1u << 2)
#define ERAND_VEL_Y     (1u << 3)
#define ERAND_VEL_Z     (1u << 4)
#define ERAND_LIFETIME  (1u << 5)

struct VertexShaderOutput
{
    float4 pos : SV_POSITION;
    float2 texcoord : TEXCOORD0;
    float4 color : COLOR0;
};

struct Particle
{
    float3 translate;      // 現在位置
    float3 prevPosition;   // translate - 60fps 1 フレームあたりの変位（Verlet積分用の速度エンコード）
    float3 scale;          // 開始時スケール
    float3 endScale;       // 終了時スケール（PFLAG_SCALE_FADE のときのみ補間先として使用）
    float3 rotate;         // 回転（オイラー角、ラジアン）
    float3 velocity;       // 速度ベクトル
    float4 startColor;     // 開始色（RGBA）
    float4 endColor;       // 終了色（RGBA）
    float lifeTime;        // 寿命（秒）
    float currentTime;     // 経過時間（秒）
    float mass;            // 質量（衝突応答用）
    uint  cellIndex;       // 空間ハッシュ用セルインデックス
    uint  flags;           // パーティクルフラグ（PFLAG_* ビットフラグ）
    // --- per-emitter からキャッシュされた物理 / Curl Noise パラメーター ---
    float damping;              // 速度減衰係数
    float collisionRestitution; // 反発係数
    float particleRadius;       // 衝突判定半径
    float noiseScale;           // Curl Noise 空間スケール
    float noiseStrength;        // Curl Noise 強度
    uint  emitterId;            // 所属エミッター ID (Update.CS で逆引き)
    float3 targetLocal;         // スポーン時の座標 (Mesh ならメッシュローカル、それ以外は world)
    float3 angularVelocity;     // 角速度（オイラー角速度、ラジアン/秒）
};

// 粒子が生きているか。数える側（IntegrateAll）と詰め直す側（ScatterCompact）で、必ず同じ条件を使う
bool IsParticleAlive(float currentTime, float lifeTime)
{
    return currentTime < lifeTime;
}

// エミッター共通構造体
struct Emitter
{
    uint   type;              // エミッタータイプ
    uint   flags;             // エミッターフラグ（EFLAG_* ビットフラグ）
    uint   emitterID;         // エミッターID
    uint   randomFlags;       // パラメータごとのランダム化フラグ
    uint   spawnLocation;     // スポーン位置種別（SPAWN_INSIDE / SPAWN_SURFACE / SPAWN_EDGE）

    float3 position;          // 中心/基準位置
    float2 scaleRangeX;       // パーティクルXサイズ範囲（最小、最大）
    float2 scaleRangeY;       // パーティクルYサイズ範囲（最小、最大）
    float2 velRangeX;         // パーティクルX速度範囲（最小、最大）
    float2 velRangeY;         // パーティクルY速度範囲（最小、最大）
    float2 velRangeZ;         // パーティクルZ速度範囲（最小、最大）
    float2 speedRange;        // EFLAG_NORMALIZE 時の速さ範囲（最小、最大）
    float2 lifeTimeRange;     // パーティクルの寿命範囲（最小、最大）
    float3 rotateMin;         // 初期回転の最小値（XYZ、度数法）
    float3 rotateMax;         // 初期回転の最大値（XYZ、度数法）
    float3 angularVelMin;     // 角速度の最小値（XYZ、度/秒）
    float3 angularVelMax;     // 角速度の最大値（XYZ、度/秒）
    float4 startColorTint;    // パーティクルの開始色（RGBA）
    float4 endColorTint;      // パーティクルの終了色（RGBA）

    uint   count;             // 1回の射出で生成するパーティクル数
    float  frequency;         // 射出頻度（秒）
    float  frequencyTime;     // 経過時間カウンター

    float  emitterLifeTime;   // エミッターの寿命（秒）
    float  emitterCurrentTime;// エミッターの経過時間

    // 球体用パラメータ
    float  radius;            // 球体の半径

    // 箱型用パラメータ
    float3 boxSize;           // 箱の大きさ（幅、高さ、奥行き）
    float3 boxRotation;       // 箱の回転（X,Y,Z軸、度数法）

    // 三角形用パラメータ
    float3 triangleV1;        // 三角形の頂点1（相対座標）
    float3 triangleV2;        // 三角形の頂点2（相対座標）
    float3 triangleV3;        // 三角形の頂点3（相対座標）

    // --- スケール縮小消滅 ---
    float3 endScaleDefault;   // EFLAG_USE_SCALE_FADE 有効時の終端スケール

    // --- Per-Emitter Target 収束 ---
    float3 targetPosition;    // 収束目標座標 (CPU 側で毎フレーム同期)
    float  convergeStiffness; // バネ係数 k
    float  convergeDamping;   // ダンパ係数 d

    // --- Mesh エミッタ ---
    uint     meshVertexSrvIndex; // Mesh 頂点 SRV (シェーダ内 register bind は固定スロット使用)
    uint     meshIndexSrvIndex;
    uint     meshTriangleCount;
    float4x4 meshWorld;
    float3   meshAabbMin;
    float3   meshAabbMax;
    uint     meshAreaPrefixSumSrvIndex; // 0 で等確率フォールバック
    float    meshTotalArea;
    uint     meshSkinnedVertexSrvIndex; // 0 で原頂点 SRV を使用

    // --- Per-Particle Spawn 拘束 ---
    float    lockStiffness;
    float    lockDamping;

    // --- per-emitter 物理 / Curl Noise パラメーター ---
    float damping;              // 速度減衰係数
    float collisionRestitution; // 反発係数
    float particleRadius;       // 衝突判定半径
    float noiseScale;           // Curl Noise 空間スケール
    float noiseStrength;        // Curl Noise 強度

    // --- 描画設定 (per-emitter) ---
    uint  blendMode;            // 描画ブレンドモード (0=Add, 1=Screen, 2=Alpha)
    uint  textureSrvIndex;      // 使用テクスチャ SRV index (0 で既定テクスチャ)

    // --- 描画モデル (per-emitter)。CPU(EmitterData) とのレイアウト一致用。VS では未使用 (描画SRVは t3/t4 経由) ---
    uint  renderVertexSrvIndex; // 描画モデル頂点 SRV index (0=既定板ポリ)
    uint  renderIndexSrvIndex;  // 描画モデルインデックス SRV index (0=既定板ポリ)
    uint  renderIndexCount;     // 描画モデルのインデックス数 (0=既定板ポリの6)
};

// オイラー角(ラジアン)から回転行列を生成。列ベクトル規約 mul(M, v) で X→Y→Z の順に回す。
// 転置するとエンジン側 Mat4x4::MakeRotateXYZ (行ベクトル規約) と一致する。
float3x3 EulerToRotationMatrix(float3 rad)
{
    float3 s, c;
    sincos(rad, s, c);

    float3x3 rotX = float3x3(
        1.0f, 0.0f, 0.0f,
        0.0f, c.x, -s.x,
        0.0f, s.x, c.x
    );
    float3x3 rotY = float3x3(
        c.y, 0.0f, s.y,
        0.0f, 1.0f, 0.0f,
        -s.y, 0.0f, c.y
    );
    float3x3 rotZ = float3x3(
        c.z, -s.z, 0.0f,
        s.z, c.z, 0.0f,
        0.0f, 0.0f, 1.0f
    );
    return mul(mul(rotZ, rotY), rotX);
}

// パーフレーム情報構造体
struct PerFrame
{
    float time;                 // 時間
    float deltaTime;            // デルタタイム
    uint activeEmitterCount;    // アクティブなエミッター数
    uint frameCount;            // GPU 乱数 seed 用フレームカウンタ
};

// PerView情報構造体
struct PerView
{
    float4x4 viewProj;          // ビュープロジェクション行列
    float4x4 billboardMat;      // ビルボード行列
};
