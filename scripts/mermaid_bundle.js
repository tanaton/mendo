// third_party/mermaid/mermaid.min.js の入口。update_js_libs.ps1 が esbuild で 1 ファイルの IIFE に束ねる。
// 公式の mermaid.min.js から図ごとの ASCII 出力 (format: 'ascii') を除いたもの。mendo は SVG しか描かないので、描く結果は
// 公式の版と変わらない。mermaid の README (Pick your diagrams) の手順で、mermaid/slim に全種類の図を、初めて描くときに
// 読む loader で登録する (公式の版と同じく、使うまで図のコードを初期化しない)。図の種類が増えたら update_js_libs.ps1 が止める。
import mermaid from 'mermaid/slim';

mermaid
    .registerPlugins([
        { id: 'flowchart', loader: () => import('@mermaid-js/diagram-flowchart') },
        { id: 'mindmap', loader: () => import('@mermaid-js/diagram-mindmap') },
        { id: 'architecture', loader: () => import('@mermaid-js/diagram-architecture') },
        { id: 'agentflow', loader: () => import('@mermaid-js/diagram-agentflow') },
        { id: 'c4', loader: () => import('@mermaid-js/diagram-c4') },
        { id: 'kanban', loader: () => import('@mermaid-js/diagram-kanban') },
        { id: 'class', loader: () => import('@mermaid-js/diagram-class') },
        { id: 'er', loader: () => import('@mermaid-js/diagram-er') },
        { id: 'gantt', loader: () => import('@mermaid-js/diagram-gantt') },
        { id: 'info', loader: () => import('@mermaid-js/diagram-info') },
        { id: 'pie', loader: () => import('@mermaid-js/diagram-pie') },
        { id: 'requirement', loader: () => import('@mermaid-js/diagram-requirement') },
        { id: 'sequence', loader: () => import('@mermaid-js/diagram-sequence') },
        { id: 'timeline', loader: () => import('@mermaid-js/diagram-timeline') },
        { id: 'gitGraph', loader: () => import('@mermaid-js/diagram-gitgraph') },
        { id: 'state', loader: () => import('@mermaid-js/diagram-state') },
        { id: 'journey', loader: () => import('@mermaid-js/diagram-journey') },
        { id: 'quadrantChart', loader: () => import('@mermaid-js/diagram-quadrant') },
        { id: 'sankey', loader: () => import('@mermaid-js/diagram-sankey') },
        { id: 'packet', loader: () => import('@mermaid-js/diagram-packet') },
        { id: 'xychart', loader: () => import('@mermaid-js/diagram-xychart') },
        { id: 'block', loader: () => import('@mermaid-js/diagram-block') },
        { id: 'eventmodeling', loader: () => import('@mermaid-js/diagram-eventmodeling') },
        { id: 'treeView', loader: () => import('@mermaid-js/diagram-treeview') },
        { id: 'radar', loader: () => import('@mermaid-js/diagram-radar') },
        { id: 'ishikawa', loader: () => import('@mermaid-js/diagram-ishikawa') },
        { id: 'treemap', loader: () => import('@mermaid-js/diagram-treemap') },
        { id: 'railroad', loader: () => import('@mermaid-js/diagram-railroad') },
        { id: 'venn', loader: () => import('@mermaid-js/diagram-venn') },
        { id: 'wardley', loader: () => import('@mermaid-js/diagram-wardley') },
        { id: 'cynefin', loader: () => import('@mermaid-js/diagram-cynefin') },
        { id: 'usecase', loader: () => import('@mermaid-js/diagram-usecase') },
        { id: 'json', loader: () => import('@mermaid-js/diagram-json') },
        { id: 'zenuml', loader: () => import('@mermaid-js/diagram-zenuml') },
    ])
    // 登録を終えてから大域に置く (MermaidEngine は読み込みのジョブを流し切ってから mermaid を引くので、失敗すれば無いことになる)。
    .then(() => {
        globalThis.mermaid = mermaid;
    });
