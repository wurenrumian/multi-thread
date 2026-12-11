import { defineConfig } from 'vitepress'
import { withMermaid } from 'vitepress-plugin-mermaid'
import TinySegmenter from 'tiny-segmenter'

const segmenter = new TinySegmenter()

const chapter = (
  text: string,
  base: string,
  items: Array<[string, string]>
) => ({
  text,
  collapsed: false,
  items: items.map(([label, file]) => ({
    text: label,
    link: file === 'index' ? `${base}/` : `${base}/${file}`,
  })),
})

export default withMermaid(
  defineConfig({
    base: process.env.BASE_PATH || '/',
    lang: 'zh-CN',
    title: 'C++ 并发与系统性能',
    description:
      '从 std::thread 到 NUMA、绑核与性能工程：一本可编译、可测量、可落地的中文并发教程。',
    cleanUrls: true,
    lastUpdated: true,
    head: [
      ['link', { rel: 'icon', type: 'image/svg+xml', href: '/logo.svg' }],
      ['meta', { name: 'theme-color', content: '#0f766e' }],
      ['meta', { property: 'og:type', content: 'website' }],
      ['meta', { property: 'og:title', content: 'C++ 并发与系统性能' }],
      [
        'meta',
        {
          property: 'og:description',
          content: '从 std::thread 到 NUMA、绑核与性能工程的中文实战教程',
        },
      ],
    ],
    markdown: {
      math: true,
      lineNumbers: true,
      theme: { light: 'github-light', dark: 'github-dark-dimmed' },
      image: { lazyLoading: true },
    },
    mermaid: {
      theme: 'neutral',
    },
    themeConfig: {
      logo: '/logo.svg',
      siteTitle: '并发与系统性能',
      nav: [
        { text: '课程', link: '/guide/' },
        {
          text: '章节',
          items: [
            { text: '01 并发基础', link: '/01-foundations/' },
            { text: '02 标准库并发', link: '/02-std-thread/' },
            { text: '03 内存模型', link: '/03-memory-model/' },
            { text: '04 并发运行时', link: '/04-runtimes/' },
            { text: '05 高性能库', link: '/05-infra-libs/' },
            { text: '06 NUMA', link: '/06-numa/' },
            { text: '07 绑核与调度', link: '/07-affinity/' },
            { text: '08 系统与硬件', link: '/08-systems/' },
          ],
        },
        { text: '实战', link: '/09-practice/' },
        { text: '速查', link: '/10-reference/checklist' },
      ],
      sidebar: [
        {
          text: '开始',
          items: [
            { text: '课程地图', link: '/guide/' },
            { text: '环境与工具链', link: '/guide/setup' },
          ],
        },
        chapter('01 · 并发基础与成本', '/01-foundations', [
          ['本章导读', 'index'],
          ['并发不是并行', 'concurrency-vs-parallelism'],
          ['进程、线程、纤程与协程', 'processes-threads-fibers'],
          ['并发的成本模型', 'cost-model'],
          ['什么时候不该开线程', 'when-not-to-thread'],
        ]),
        chapter('02 · C++ 标准并发设施', '/02-std-thread', [
          ['本章导读', 'index'],
          ['std::thread 与 jthread', 'thread'],
          ['互斥量与锁', 'mutex'],
          ['条件变量', 'condition-variable'],
          ['原子类型', 'atomic'],
          ['future、promise 与 async', 'futures'],
          ['latch、barrier、semaphore', 'coordination'],
          ['停止令牌与合作式取消', 'stop-token'],
          ['thread_local 与线程局部状态', 'thread-local'],
        ]),
        chapter('03 · 内存模型与无锁', '/03-memory-model', [
          ['本章导读', 'index'],
          ['happens-before 与顺序一致', 'happens-before'],
          ['memory_order 六种语义', 'memory-order'],
          ['原子操作实战', 'atomics-in-depth'],
          ['伪共享与缓存行', 'false-sharing'],
          ['数据竞争、死锁与排查', 'hazards'],
        ]),
        chapter('04 · 并发运行时与任务库', '/04-runtimes', [
          ['本章导读与选型矩阵', 'index'],
          ['oneTBB', 'tbb'],
          ['OpenMP', 'openmp'],
          ['Taskflow', 'taskflow'],
          ['HPX', 'hpx'],
          ['std::execution 与 Sender/Receiver', 'stdexec'],
          ['Seastar 与 thread-per-core', 'seastar'],
        ]),
        chapter('05 · 高性能基础设施库', '/05-infra-libs', [
          ['本章导读', 'index'],
          ['无锁队列', 'lockfree-queues'],
          ['内存分配器', 'allocators'],
          ['分配器的设计维度', 'allocator-design'],
          ['SIMD 与向量化', 'simd'],
          ['数值与深度学习库', 'numerics'],
          ['网络与事件循环', 'networking'],
          ['性能分析工具', 'profiling'],
        ]),
        chapter('06 · NUMA 架构', '/06-numa', [
          ['本章导读', 'index'],
          ['节点、拓扑与访问距离', 'topology'],
          ['first-touch 与页落点', 'first-touch'],
          ['分配策略与 API', 'allocation'],
          ['NUMA 感知的调度', 'scheduling'],
          ['测量与诊断', 'measurement'],
        ]),
        chapter('07 · 绑核与调度', '/07-affinity', [
          ['本章导读', 'index'],
          ['Linux 绑核', 'linux'],
          ['Windows 绑核', 'windows'],
          ['用 hwloc 描述拓扑', 'hwloc'],
          ['隔离核与 cgroup', 'isolation'],
          ['实时调度与优先级', 'realtime'],
        ]),
        chapter('08 · 系统与硬件', '/08-systems', [
          ['本章导读', 'index'],
          ['缓存层次与一致性', 'cache'],
          ['TLB 与大页', 'tlb-hugepages'],
          ['内存带宽与预取', 'memory-bandwidth'],
          ['IO 模型：epoll 与 io_uring', 'io'],
          ['中断、网卡与软中断', 'interrupts'],
          ['性能工具箱', 'toolbox'],
        ]),
        chapter('09 · 动手实战', '/09-practice', [
          ['本章导读', 'index'],
          ['手写线程池', 'thread-pool'],
          ['work-stealing 调度器', 'work-stealing'],
          ['NUMA 感知流水线', 'numa-pipeline'],
          ['低延迟服务案例', 'low-latency'],
          ['基准测试方法论', 'benchmarking'],
        ]),
        chapter('10 · 速查与延伸', '/10-reference', [
          ['速查索引', 'index'],
          ['调优检查清单', 'checklist'],
          ['术语表', 'glossary'],
          ['延伸阅读', 'reading'],
        ]),
      ],
      outline: { level: [2, 3], label: '本页目录' },
      docFooter: { prev: '上一篇', next: '下一篇' },
      lastUpdated: {
        text: '最后更新',
        formatOptions: { dateStyle: 'medium', timeStyle: 'short' },
      },
      darkModeSwitchLabel: '主题',
      lightModeSwitchTitle: '切换到浅色模式',
      darkModeSwitchTitle: '切换到深色模式',
      sidebarMenuLabel: '目录',
      returnToTopLabel: '回到顶部',
      externalLinkIcon: true,
      langMenuLabel: '语言',
      footer: {
        message:
          '示例默认使用 Windows clang（MSYS2 clang64）与 C++23；NUMA 多节点实验需在 Linux / WSL2 上进行。',
        copyright: '以教学为目的编写 · 代码可自由用于学习',
      },
      search: {
        provider: 'local',
        options: {
          detailedView: true,
          miniSearch: {
            options: {
              tokenize: (text: string) => segmenter.segment(text),
              processTerm: (term: string) => term.toLowerCase(),
            },
            searchOptions: {
              fuzzy: 0.2,
              prefix: true,
              boost: { title: 4, text: 2, titles: 1 },
            },
          },
          translations: {
            button: {
              buttonText: '搜索文档',
              buttonAriaLabel: '搜索文档',
            },
            modal: {
              noResultsText: '没有找到相关结果',
              resetButtonTitle: '清除查询条件',
              footer: {
                selectText: '选择',
                navigateText: '切换',
                closeText: '关闭',
              },
            },
          },
        },
      },
    },
  })
)
