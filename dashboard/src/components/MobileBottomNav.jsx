import React from 'react';
import { LayoutDashboard, Sliders, BarChart3, Activity, Box } from 'lucide-react';

export default function MobileBottomNav({
  currentUser,
  activeTab = 'overview',
  onSelectOverview,
  onSelectCharts,
  onOpenManual,
  onOpenDetails,
  onToggleCompactMode
}) {
  const isAdmin = currentUser?.role === 'admin';

  const navItems = [
    {
      id: 'overview',
      label: 'Tổng quan',
      icon: LayoutDashboard,
      onClick: onSelectOverview
    },
    {
      id: 'charts',
      label: 'Biểu đồ',
      icon: BarChart3,
      onClick: onSelectCharts
    },
    {
      id: 'details',
      label: 'Thông số',
      icon: Activity,
      onClick: onOpenDetails
    },
    ...(isAdmin
      ? [
          {
            id: 'manual',
            label: 'Điều khiển',
            icon: Sliders,
            onClick: onOpenManual
          }
        ]
      : []),
    {
      id: 'compact',
      label: '3D',
      icon: Box,
      onClick: onToggleCompactMode
    }
  ];

  return (
    <nav
      aria-label="Mobile Navigation Bar"
      className="sm:hidden fixed bottom-0 inset-x-0 z-50 bg-white/95 dark:bg-slate-900/95 backdrop-blur-md border-t border-zinc-200 dark:border-slate-800 px-1.5 pt-1.5 shadow-lg safe-area-bottom transition-colors"
    >
      <div className="flex items-stretch justify-around max-w-md mx-auto gap-1">
        {navItems.map((item) => {
          const IconComponent = item.icon;
          const isActive = activeTab === item.id;
          return (
            <button
              key={item.id}
              type="button"
              onClick={item.onClick}
              aria-current={isActive ? 'page' : undefined}
              className={`flex-1 min-w-0 flex flex-col items-center justify-center gap-0.5 py-1 px-1 rounded transition-colors cursor-pointer ${
                isActive
                  ? 'text-blue-700 dark:text-sky-400'
                  : 'text-zinc-600 dark:text-slate-300 hover:text-zinc-900 dark:hover:text-white'
              }`}
            >
              <div
                className={`w-8 h-7 rounded flex items-center justify-center border transition-colors ${
                  isActive
                    ? 'bg-blue-600 border-blue-500 text-white shadow-xs'
                    : 'bg-zinc-100 dark:bg-slate-800 border-zinc-300 dark:border-slate-700 text-zinc-700 dark:text-slate-200'
                }`}
              >
                <IconComponent className="w-4 h-4" />
              </div>
              <span
                className={`text-[10.5px] leading-tight whitespace-nowrap truncate max-w-full ${
                  isActive ? 'font-bold' : 'font-medium'
                }`}
              >
                {item.label}
              </span>
            </button>
          );
        })}
      </div>
    </nav>
  );
}
